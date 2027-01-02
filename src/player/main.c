/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * The native player: the launcher window a user sees first.
 *
 * main() reads the command line, loads the user's library and settings
 * (player_state.c), opens the SDL3 window and runs the event loop. Each frame
 * draws the active screen with the nk_ui launcher in src/player/ui/, which
 * draws every view. Slow work runs on its own thread so the window stays
 * responsive:
 *   - staging copies a disc's files into the user's per-title folder
 *     (setup_staging.c, src/core/nk_iso.c);
 *   - the package jobs check and build a title's runtime package
 *     (package_builder.c, which runs `tools/nk_cli.py build-package`);
 *   - the launch job starts the built game as its own process
 *     (src/core/nk_launch.c).
 *
 * The UI regression tests drive these paths from scripted events. main.c
 * reaches that harness only through the player_ui_test_* hooks of
 * player_ui_test.h (the harness is player_ui_test.c); the shipped player's
 * hooks are empty.
 */

#include "player_state.h"
#include "cover_art.h"
#include "package_builder.h"
#include "iso_reader.h"
#include "ui/player_ui_nk.h"
#include "ui/launcher_secret.h" /* Settings' launcher theme row (player_ui_cycle_launcher_theme) */
#include "nk_input_profile.h"
#include "nk_title_manifest.h"
#include "nk_ui_widgets.h"
#include "nk_disc_chd.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_dialog.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "setup_staging.h"
#include "player_ui_test.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_data_migrate.h"
#include "nk_portable.h"
#include "nk_json.h"
#include "player_host.h"
#include "nk_achievements.h"
#include "nk_adhoc_relay_client.h"
#include "nk_cheats.h"
#include "nk_psp_keystore.h"
#include "nk_ui_image.h"
#include "nk_ui_text.h"

typedef struct PlayerRun PlayerRun;
typedef struct PlayerAchHttpJob PlayerAchHttpJob;
static void player_achievements_settings_action(PlayerRun *run, PlayerUiSettingsOp op);
static void player_follow_go_offline(PlayerRun *run);
static void player_achievements_prepare_launch(PlayerRun *run, PlayerLaunchWork *work);
static void player_achievements_stop_channel(PlayerRun *run);
static void player_achievements_end_frames(PlayerRun *run);
static void player_achievements_release_channel(PlayerRun *run);
static void player_run_stop_storage(PlayerRun *run);
static void player_cheat_db_close(PlayerApp *app);
static void player_steam_art_settings_action(PlayerRun *run, PlayerUiSettingsOp op);

static const char k_invalid_disc_message[] = NK_UI_STR(ERROR_NOT_A_PSP_DISC);
static const char k_ach_credential_target[] = NK_APP_COMPACT_ID "/RetroAchievements";
/* The token's store: Windows Credential Manager, or in a UI regression build the run's own
   memory (player_ui_test_credential_*, #4760), so no test reads or writes the PC's store. */
static bool player_ach_credential_read(char *username, size_t username_size, char *token,
                                       size_t token_size) {
    return PLAYER_UI_TEST_BUILD
               ? player_ui_test_credential_read(username, username_size, token, token_size)
               : nk_platform_credential_read(k_ach_credential_target, username, username_size,
                                             token, token_size);
}
static bool player_ach_credential_write(const char *username, const char *token) {
    return PLAYER_UI_TEST_BUILD
               ? player_ui_test_credential_write(username, token)
               : nk_platform_credential_write(k_ach_credential_target, username, token);
}
static bool player_ach_credential_delete(void) {
    return PLAYER_UI_TEST_BUILD ? player_ui_test_credential_delete()
                                : nk_platform_credential_delete(k_ach_credential_target);
}
/* The user's own SteamGridDB API key (#2810), kept as the token above is: the PC's credential
   store or nothing. In a UI regression build the store is the file its test names, if any
   (player_ui_test_steam_art_store_*), so no test reads or writes the PC's. */
static const char k_steam_art_credential_target[] = NK_APP_COMPACT_ID "/SteamGridDB";
static const char k_steam_art_credential_user[] = "API key";
static bool player_steam_art_store_available(void) {
    return PLAYER_UI_TEST_BUILD ? player_ui_test_steam_art_store_available()
                                : nk_platform_credential_store_available();
}
static bool player_steam_art_credential_read(char *key, size_t key_size) {
    char user[64];
    return PLAYER_UI_TEST_BUILD
               ? player_ui_test_steam_art_store_read(key, key_size)
               : nk_platform_credential_read(k_steam_art_credential_target, user, sizeof(user),
                                             key, key_size);
}
static bool player_steam_art_credential_write(const char *key) {
    return PLAYER_UI_TEST_BUILD
               ? player_ui_test_steam_art_store_write(key)
               : nk_platform_credential_write(k_steam_art_credential_target,
                                              k_steam_art_credential_user, key);
}
static bool player_steam_art_credential_delete(void) {
    return PLAYER_UI_TEST_BUILD ? player_ui_test_steam_art_store_delete()
                                : nk_platform_credential_delete(k_steam_art_credential_target);
}
#define PLAYER_ACH_HTTP_BODY_MAX (4u * 1024u * 1024u)
/* Badge pictures (nk_ach_request_badge): the decoded ones this run keeps
   (PLAYER_ACH_BADGE_SLOTS, player_state.h), and their files in <data>/achievements-badges, at
   most PLAYER_ACH_BADGE_CACHE_FILES_MAX. Past either, a badge is not kept: the page draws its
   own icon for it. */
#define PLAYER_ACH_BADGE_DIR "achievements-badges"
enum {
    PLAYER_ACH_HTTP_EVENT_CODE = 0x5241
};

static bool player_view_is_library(PlayerView view) {
    return view == VIEW_LIBRARY || view == PLAYER_VIEW_READY_LIBRARY;
}

static bool player_populate_inspected_game(PlayerApp *app, const char *iso_path,
                                           const char *source_image_path,
                                           const IsoInspectResult *result,
                                           char *error, size_t error_len) {
    if (!app || !iso_path || !result) return false;
    GameRecord *game = &app->inspecting_game;
    memset(game, 0, sizeof(*game));
    /* A prototype disc keyed v2 whose v1 key an entry made before v2 holds is that
       entry's disc, added again under its old key, with the title catalog searched
       again under that key; any other disc keeps its own key. */
    IsoInspectResult keyed = *result;
    game->disc_key_version = iso_inspect_result_for_library(&keyed, app->library.entries,
                                                            app->library.count);
    result = &keyed;
    char root[NK_MAX_PATH];
    bool refused = player_app_title_profile_refusal_for_disc(app, keyed.disc_id, NULL, 0);
    return iso_populate_game(game, iso_path, source_image_path, result,
                             player_app_data_root(app, root, sizeof(root)) ? root : NULL,
                             refused, error, error_len);
}

/* A picked file the player refuses by name: the wizard's status line, or the
   error card everywhere else. */
static void player_show_picked_refusal(PlayerApp *app, const char *code, const char *title,
                                       const char *message) {
    if (app->active_view == VIEW_SETUP_WIZARD) {
        player_app_wizard_refuse(app, code, message);
    } else {
        player_app_set_pick_again_error(app, code, title, message, VIEW_LIBRARY);
    }
}

/* A picked (or converted, or expanded) disc image: inspect it and continue in
   the view it was picked from. source_image_path names the compressed image an
   expanded .iso came from (NULL otherwise). */
static void player_take_picked_disc_from(PlayerApp *app, const char *selected_path,
                                         const char *source_image_path) {
    IsoInspectResult res;
    if (iso_inspect_file(selected_path, &res)) {
        char profile_error[256] = "";
        if (!player_populate_inspected_game(app, selected_path, source_image_path, &res,
                                            profile_error, sizeof(profile_error))) {
            if (app->active_view == VIEW_SETUP_WIZARD) {
                player_app_wizard_reset_extraction(app);
                app->wizard.iso_selected = false;
                snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                         "%s", profile_error[0] ? profile_error : "Experimental profile could not be saved.");
            } else {
                player_app_set_error(app, "EXPERIMENTAL_PROFILE_FAILED",
                                     "Could not save experimental profile",
                                     profile_error[0] ? profile_error : "Experimental profile could not be saved.",
                                     "Back to library", VIEW_LIBRARY);
            }
            return;
        }
        if (player_app_open_showcase_image(app, &app->inspecting_game)) return;
        app->inspecting_game.is_prepared = false;
        app->inspecting_game.prepared_root[0] = '\0';

        if (app->active_view == VIEW_SETUP_WIZARD) {
            player_app_wizard_reset_extraction(app);
            app->wizard.iso_selected = true;
            app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
            if (app->inspecting_game.is_experimental) {
                snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                         "Not tested with this game yet. The Verify step shows what Nakagawa checked.");
            } else {
                snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                         "Disc image read: %s (%s). The Verify step shows what Nakagawa checked.",
                         res.title_name, app->inspecting_game.disc_id);
            }
        } else if (app->inspecting_game.is_experimental) {
            player_app_set_view(app, VIEW_EXPERIMENTAL_TITLE);
        } else if (res.is_supported) {
            player_app_set_view(app, VIEW_SUPPORTED_TITLE);
        } else {
            player_app_set_view(app, VIEW_UNSUPPORTED_TITLE);
        }
        player_app_build_compatibility_preflight(app, res.success, res.param_sfo_parsed,
                                                  &res.executables);
    } else {
        const bool named_boundary = res.boundary_code[0] != '\0';
        const char *message = res.error_message[0]
            ? res.error_message
            : "The selected file isn't a valid disc image.";
        if (app->active_view == VIEW_SETUP_WIZARD && !named_boundary) {
            player_app_wizard_reset_extraction(app);
            app->wizard.iso_selected = false;
            snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                     "%s", k_invalid_disc_message);
        } else if (named_boundary) {
            player_show_picked_refusal(app, res.boundary_code,
                                       player_disc_refusal_title(res.boundary_code), message);
        } else {
            player_app_set_pick_again_error(app, "ISO_CORRUPT", "Not a PSP disc image",
                                            k_invalid_disc_message, VIEW_LIBRARY);
        }
    }
}

static void player_take_picked_disc(PlayerApp *app, const char *selected_path) {
    player_take_picked_disc_from(app, selected_path, NULL);
}

/* A compressed disc image (.cso, .zso, .chd): checked here, then read whole
   for its identity on the conversion worker and expanded once into a private
   ISO, which is imported exactly as a picked .iso. An expansion of a file with
   the same bytes is used as it is; anything the player cannot read is refused
   by name. */
static void player_take_picked_compressed(PlayerApp *app, const char *path) {
    PlayerPsnPackage package;
    char code[48];
    char message[512];
    if (!player_disc_image_inspect(path, &package, code, sizeof(code), message,
                                   sizeof(message))) {
        player_show_picked_refusal(app, code, player_disc_refusal_title(code), message);
        return;
    }
    if (package.iso_ready) {
        printf("[PLAYER] Disc image %s: using its expanded disc image\n",
               nk_disc_format_extension(package.disc_format));
        player_take_picked_disc_from(app, package.iso_path, package.pbp_path);
        return;
    }
    printf("[PLAYER] Disc image %s: reading it, then expanding it unless it was added before\n",
           nk_disc_format_extension(package.disc_format));
    player_app_psn_conversion_begin(app, &package);
}

/* A PSN release of a UMD game (#295 phase 2): converted once into a private
   ISO on the conversion worker, then imported exactly as a picked disc. The
   worker reads the package whole for its identity, and a conversion of the
   same package already in place is used as it is; other packages are refused
   by name. */
static void player_take_picked_package(PlayerApp *app, const char *path) {
    PlayerPsnPackage package;
    char code[48];
    char message[512];
    if (!player_psn_package_inspect(path, &package, code, sizeof(code), message,
                                    sizeof(message))) {
        if (strcmp(code, "HOMEBREW_ALREADY_ADDED") == 0) {
            player_app_refuse_homebrew_elsewhere(app, &package, NULL, 0u);
        } else {
            player_show_picked_refusal(app, code, "Package not supported", message);
        }
        return;
    }
    if (package.iso_ready) {
        printf("[PLAYER] PSN package %s: using its converted disc image\n", package.disc_id);
        player_take_picked_disc_from(app, package.iso_path,
            player_app_content_import_matches(app, path) ||
            player_stage_path_is_imported_disc(path) ? path : NULL);
        return;
    }
    printf("[PLAYER] PSN package %s: converting it into a disc image\n", package.disc_id);
    player_app_psn_conversion_begin(app, &package);
}


typedef enum {
    CONTENT_IMPORT_RUNNING = 0,
    CONTENT_IMPORT_DONE,
    CONTENT_IMPORT_ABANDONED
} PlayerContentImportState;

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt state;
    SDL_AtomicInt cancelled;
    SDL_AtomicInt percent;
    bool font;
    bool ok;
    bool line_shown;  /* its progress line is on the page */
    bool waited;      /* fonts that waited for another copy: no page's end cancels them */
    PlayerView origin;
    WizardStep wizard_step;
    unsigned flow_serial;
    char *uri;
    /* A font pick (#4031): every picked document, checked and imported in turn into
       font_result. font_document is the result of the document being copied now, font_check
       whether that copy is only checked, font_checked the outcome of its earlier check (NULL
       when it had none), and font_step of font_steps which copy it is. */
    PlayerFontPick *fonts;
    NkFontImportResult *font_document;
    bool font_check;
    const NkFontFileOutcome *font_checked;
    int font_step;
    int font_steps;
    PlayerStageImportLease *lease;
    /* The copy before this one, not kept: finished first, since it holds the imports lock. */
    PlayerStageImportLease *declined;
    char library_path[NK_MAX_PATH];
    char data_root[NK_MAX_PATH];
    char dir[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char document_name[256];
    char error[256];
    NkFontImportResult font_result;
    /* A pick of decrypted program files (#4871), for the files this report names; NULL for the
       other kinds. */
    PlayerFontPick *program_files;
    PlayerInputReport needed;
    PlayerInputFilesResult program_result;
} PlayerContentImport;

/* Only the main thread owns the job pointer. The worker owns the stream
 * and the result until it publishes completion. */
static PlayerContentImport *s_content_import;
/* A disc's copy that ended, until its card can open (player_app_content_import_place). */
static PlayerContentImport *s_import_ready;

static bool content_import_cancelled(void *ctx) {
    PlayerContentImport *job = (PlayerContentImport *)ctx;
    return SDL_GetAtomicInt(&job->cancelled) != 0;
}

static void content_import_progress(void *ctx, uint64_t copied, int64_t expected) {
    PlayerContentImport *job = (PlayerContentImport *)ctx;
    if (expected > 0) {
        int percent = copied >= (uint64_t)expected ? 100 : (int)(copied * 100 / (uint64_t)expected);
        /* A font pick's progress is over all of its copies. */
        if (job->font && job->font_steps > 1) {
            percent = (job->font_step * 100 + percent) / job->font_steps;
        }
        SDL_SetAtomicInt(&job->percent, percent);
    }
}

static bool content_import_font(void *ctx, const char *path, const char *name,
                                char *error, size_t error_size) {
    PlayerContentImport *job = (PlayerContentImport *)ctx;
    (void)path;
    if (job->font_check) {
        return nk_font_check_named_file(job->dir, name, job->font_document, error, error_size);
    }
    if (job->font_checked) {
        return nk_font_import_checked_file(job->data_root, job->dir, name, job->font_checked,
                                           job->font_document, error, error_size);
    }
    return nk_font_import_named_file(job->data_root, job->dir, name,
                                    job->font_document, error, error_size);
}

/* Deletes a copy that was not kept. That reads the whole copy first, up to 2 GB, so it has
 * a worker of its own (#5531). The pending record stays until the copy is gone, so one that
 * does not finish is recovered at the next start. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    bool ok;
    PlayerStageImportLease *lease;
} PlayerImportDiscard;

static PlayerImportDiscard *s_import_discard;

/* A worker whose job the launcher reads and frees once `done` is 1. Closing waits for none, or for
   a bounded time: a job whose worker still runs then is the worker's to free, since on Android the
   process can live on. */

/* The worker's last step. True: the launcher has closed, and the job is freed here. */
static bool player_worker_ends_alone(SDL_AtomicInt *done) {
    return !SDL_CompareAndSwapAtomicInt(done, 0, 1);
}

/* Closing. True: the worker still runs, and the job is its own from here: it can be gone when this
   returns, so the caller reads nothing of it any more. */
static bool player_worker_let_go(SDL_Thread *thread, SDL_AtomicInt *done) {
    if (!SDL_CompareAndSwapAtomicInt(done, 0, -1)) return false;
    SDL_DetachThread(thread);
    return true;
}

/* The same, and a worker that has ended is joined: its job is the caller's to free. */
static bool player_worker_left(SDL_Thread *thread, SDL_AtomicInt *done) {
    if (player_worker_let_go(thread, done)) return true;
    SDL_WaitThread(thread, NULL);
    return false;
}

static int SDLCALL content_import_discard_worker(void *ctx) {
    PlayerImportDiscard *job = (PlayerImportDiscard *)ctx;
    job->ok = player_stage_finish_import(job->lease, false);
    if (player_worker_ends_alone(&job->done)) free(job);
    return 0;
}

static bool content_import_discard_start(PlayerStageImportLease *lease) {
    PlayerImportDiscard *job = (PlayerImportDiscard *)calloc(1, sizeof(*job));
    if (!job) return false;
    job->lease = lease;
    job->thread = SDL_CreateThread(content_import_discard_worker, "import-discard", job);
    if (!job->thread) {
        free(job);
        return false;
    }
    s_import_discard = job;
    return true;
}

/* Starts the worker for a copy that was just declined, and takes a finished one's result. */
static void content_import_discard_poll(PlayerApp *app) {
    if (s_import_discard && SDL_GetAtomicInt(&s_import_discard->done)) {
        SDL_WaitThread(s_import_discard->thread, NULL);
        if (!s_import_discard->ok) player_app_note_import_unfinished(app);
        free(s_import_discard);
        s_import_discard = NULL;
    }
    if (!s_import_discard) player_app_discard_import(app, content_import_discard_start);
}

/* How long closing waits for a worker that deletes files to reach a safe point. */
#define PLAYER_CLOSE_WORKER_WAIT_MS 10000u

static bool player_wait_done(SDL_AtomicInt *done) {
    const uint64_t start = SDL_GetTicks();
    while (!SDL_GetAtomicInt(done)) {
        if (SDL_GetTicks() - start >= PLAYER_CLOSE_WORKER_WAIT_MS) return false;
        SDL_Delay(5u);
    }
    return true;
}

static void content_import_discard_shutdown(PlayerApp *app) {
    content_import_discard_poll(app);
    if (!s_import_discard) return;
    if (player_wait_done(&s_import_discard->done) ||
        !player_worker_let_go(s_import_discard->thread, &s_import_discard->done)) {
        content_import_discard_poll(app);
        return;
    }
    s_import_discard = NULL;   /* the next start finds the pending record */
    fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: Closing before the declined copy was checked. "
                    "It will be recovered.\n");
    fflush(stderr);
}

static void content_import_release(PlayerContentImport *job) {
    if (!player_stage_finish_import(job->lease, false)) {
        fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: The abandoned copy needs recovery.\n");
    }
    player_font_pick_free(job->fonts);
    player_font_pick_free(job->program_files);
    free(job->uri);
    free(job);
}

static PlayerStageImportOptions content_import_options(PlayerContentImport *job) {
    PlayerStageImportOptions options = {
        .max_bytes = job->font ? 64ULL * 1024 * 1024 : 2ULL * 1024 * 1024 * 1024,
        .keep_digest = !job->font,
        .lease = job->font ? NULL : &job->lease,
        .library_path = job->library_path,
        .cancelled = content_import_cancelled,
        .progress = content_import_progress,
        .consume = job->font ? content_import_font : NULL,
        .callback_ctx = job,
    };
    return options;
}

/* One document of a font pick (player_font_import_documents), copied into the font inbox
   and checked or imported from there by content_import_font. */
static bool content_import_font_document(void *ctx, int step, int steps, const char *uri,
                                         bool check_only, const NkFontFileOutcome *checked,
                                         NkFontImportResult *one,
                                         char *name, size_t name_size,
                                         char *error, size_t error_size) {
    PlayerContentImport *job = (PlayerContentImport *)ctx;
    char path[NK_MAX_PATH];
    job->font_document = one;
    job->font_check = check_only;
    job->font_checked = checked;
    job->font_step = step;
    job->font_steps = steps;
    return player_host_import_content_uri(uri, job->dir, true, content_import_options(job),
                                          path, sizeof(path), NULL, name, name_size,
                                          error, error_size);
}

/* A pick of program files (player_input_files_run): one document's name, its copy into the inbox,
   and the progress over all of them. */
static bool content_import_program_name(void *ctx, const char *uri, char *name, size_t name_size) {
    (void)ctx;
    return player_host_document_name(uri, name, name_size);
}

static bool content_import_program_file(void *ctx, const char *uri, const char *dest_dir,
                                        const PlayerStageImportOptions *options, char *error,
                                        size_t error_size) {
    (void)ctx;
    return player_host_import_content_uri(uri, dest_dir, false, *options, NULL, 0u, NULL, NULL, 0u,
                                          error, error_size);
}

static void content_import_program_progress(void *ctx, int percent) {
    SDL_SetAtomicInt(&((PlayerContentImport *)ctx)->percent, percent);
}

static int SDLCALL content_import_worker(void *ctx) {
    PlayerContentImport *job = (PlayerContentImport *)ctx;
    if (!player_stage_finish_import(job->declined, false)) {
        fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: The declined copy needs recovery.\n");
    }
    job->declined = NULL;
    if (job->program_files) {
        const PlayerInputFilesJob files = {
            .pick = job->program_files,
            .needed = &job->needed,
            .inbox = job->dir,
            .document_name = content_import_program_name,
            .copy = content_import_program_file,
            .cancelled = content_import_cancelled,
            .progress = content_import_program_progress,
            .ctx = job,
        };
        player_input_files_run(&files, &job->program_result);
    } else if (job->font) {
        job->ok = player_font_import_documents(job->fonts, content_import_font_document,
                                               content_import_cancelled, job, &job->font_result,
                                               job->error, sizeof(job->error));
    } else if (player_host_disc_document(job->uri, job->path, sizeof(job->path),
                                         job->document_name, sizeof(job->document_name))) {
        job->ok = true;
    } else {
        job->ok = player_host_import_content_uri(job->uri, job->dir, false,
                                                content_import_options(job), job->path,
                                                sizeof(job->path), NULL, job->document_name,
                                                sizeof(job->document_name), job->error, sizeof(job->error));
    }
    if (!SDL_CompareAndSwapAtomicInt(&job->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_DONE)) {
        content_import_release(job);
    }
    return 0;
}

static void content_import_refused(PlayerApp *app, bool font, const char *error) {
    if (font) {
        (void)player_app_note_font_import(app, NULL, error);
    } else {
        player_show_picked_refusal(app, "DISC_IMPORT_FAILED", "Disc not added", error);
    }
}

/* A disc image's document (uri), or a font pick's documents (fonts, owned from here on). */
static void content_import_start(PlayerApp *app, const char *uri, PlayerFontPick *fonts) {
    bool font = fonts != NULL;
    PlayerContentImport *job = (PlayerContentImport *)calloc(1, sizeof(*job));
    if (!job) {
        player_font_pick_free(fonts);
        content_import_refused(app, font, "Out of memory while starting the import.");
        return;
    }
    job->fonts = fonts;
    char sep = nk_platform_path_separator();
    int n = -1;
    if (nk_platform_get_app_data_dir(job->data_root, sizeof(job->data_root))) {
        n = font ? snprintf(job->dir, sizeof(job->dir), "%s%cimports%cfonts", job->data_root, sep, sep)
                 : snprintf(job->dir, sizeof(job->dir), "%s%cimports", job->data_root, sep);
    }
    if (n <= 0 || (size_t)n >= sizeof(job->dir)) {
        content_import_release(job);
        content_import_refused(app, font, "Nakagawa could not locate its imports folder.");
        return;
    }
    if (!font) {
        size_t uri_size = strlen(uri) + 1u;
        job->uri = (char *)malloc(uri_size);
        if (!job->uri) {
            content_import_release(job);
            content_import_refused(app, font, "Out of memory while retaining the picked document.");
            return;
        }
        memcpy(job->uri, uri, uri_size);
    }
    snprintf(job->library_path, sizeof(job->library_path), "%s", app->library.library_path);
    job->font = font;
    job->origin = app->active_view;
    job->wizard_step = app->wizard.step;
    job->flow_serial = app->content_flow_serial;
    SDL_SetAtomicInt(&job->percent, -1);
    if (!font) {
        job->declined = app->declined_content_import;
        app->declined_content_import = NULL;
    }
    job->thread = SDL_CreateThread(content_import_worker, "content-import", job);
    if (!job->thread) {
        if (job->declined) app->declined_content_import = job->declined;
        content_import_release(job);
        content_import_refused(app, font, "Nakagawa could not start the import worker.");
        return;
    }
    s_content_import = job;
    app->disc_copy_running = !font;
}

/* The picked program files, copied for the game the page asked for. */
static void content_import_start_program_files(PlayerApp *app, PlayerFontPick *files) {
    PlayerInputFilesResult refused = {0};
    const PlayerInputReport *needed = player_app_input_files_needed(app);
    PlayerContentImport *job = needed ? (PlayerContentImport *)calloc(1, sizeof(*job)) : NULL;
    if (job && player_stage_program_inbox(job->dir, sizeof(job->dir))) {
        job->program_files = files;
        job->needed = *needed;
        job->origin = app->active_view;
        job->wizard_step = app->wizard.step;
        job->flow_serial = app->content_flow_serial;
        SDL_SetAtomicInt(&job->percent, -1);
        job->thread = SDL_CreateThread(content_import_worker, "program-files", job);
        if (job->thread) {
            s_content_import = job;
            return;
        }
        job->program_files = NULL;
    }
    if (job) content_import_release(job);
    player_font_pick_free(files);
    if (!needed) return;
    fprintf(stderr, "[PLAYER] The copy of the chosen program files could not start.\n");
    snprintf(refused.note, sizeof(refused.note), "%s", NK_UI_STR(INPUT_FILES_NOT_STARTED));
    player_app_input_files_done(app, &refused, true);
}

/* The last disc the player picked, until no copy runs (#5923), and the page it was picked on. */
typedef struct {
    char *path;
    PlayerView view;
    WizardStep step;
    unsigned flow_serial;
} PlayerNextDisc;
static PlayerNextDisc s_next_disc;

/* Everything that waits for the library: a copy that ended, and a disc not yet copied. */
static void content_import_forget_waiting(void) {
    if (s_import_ready) content_import_release(s_import_ready);
    s_import_ready = NULL;
    SDL_free(s_next_disc.path);
    memset(&s_next_disc, 0, sizeof(s_next_disc));
}

static void content_import_shutdown(PlayerApp *app) {
    /* A finished copy that waits for the library is declined as a finished worker's is, below: that
       can read the whole file again, which closing waits for only so long. */
    if (s_import_ready && s_import_ready->lease && !app->declined_content_import) {
        app->declined_content_import = s_import_ready->lease;
        s_import_ready->lease = NULL;
    }
    content_import_forget_waiting();
    PlayerContentImport *job = s_content_import;
    if (!job) return;
    SDL_Thread *thread = job->thread;
    SDL_SetAtomicInt(&job->cancelled, 1);
    s_content_import = NULL;
    app->disc_copy_running = false;
    /* SDL_IOStream cannot interrupt a synchronous provider call. Transfer
     * ownership of a running job to the worker, including its stream and
     * lease. The worker rolls back when I/O returns, or startup recovers it. */
    if (SDL_CompareAndSwapAtomicInt(&job->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_ABANDONED)) {
        fprintf(stderr, "[PLAYER] DISC_IMPORT_FAILED: Closing without waiting for the document "
                        "provider. The incomplete import will be recovered.\n");
        fflush(stderr);
        SDL_DetachThread(thread);
        return;
    }
    SDL_WaitThread(thread, NULL);
    if (job->lease && !app->declined_content_import) {
        app->declined_content_import = job->lease;
        job->lease = NULL;
    }
    content_import_release(job);
}

/* A disc image the picker chose or the user dropped, on the main thread: remembered as
   the picker's next folder, then inspected, converted or expanded by its kind. */
static void player_inspect_picked_file(PlayerApp *app, const char *selected_path) {
    player_ui_test_report_pick_taken("disc");
    printf("[PLAYER] ISO Selected: %s\n", selected_path);
    if (player_app_refuse_missing_file(app, selected_path)) return;
    if (!nk_disc_document(selected_path)) player_app_remember_picker_folder(app, selected_path, false);
    if (player_path_is_pbp_package(selected_path)) {
        player_take_picked_package(app, selected_path);
        return;
    }
    if (nk_disc_image_format(selected_path) != NK_DISC_FORMAT_NONE) {
        player_take_picked_compressed(app, selected_path);
        return;
    }
    player_take_picked_disc(app, selected_path);
}

static void player_take_picked_file(PlayerApp *app, const char *selected_path) {
    if (app->wizard.is_extracting || app->psn_conversion_active || s_content_import) return;
    player_app_finish_content_import(app, false);
    if (player_stage_is_content_uri(selected_path)) {
        content_import_start(app, selected_path, NULL);
        return;
    }
    player_inspect_picked_file(app, selected_path);
}

/* The last disc picked wins: the one being copied is cancelled, and its worker removes the half
   copy, as after a Cancel. The new one starts when that has ended (content_import_start_next). */
static void content_import_pick_disc(PlayerApp *app, const char *path) {
    char *copy = SDL_strdup(path);
    if (!copy) {
        content_import_refused(app, false, "Out of memory retaining the picked file.");
        return;
    }
    if (s_content_import && !s_content_import->font) {
        SDL_SetAtomicInt(&s_content_import->cancelled, 1);
    }
    content_import_forget_waiting();
    s_next_disc = (PlayerNextDisc){ copy, app->active_view, app->wizard.step,
                                    app->content_flow_serial };
}

static void content_import_start_next(PlayerApp *app) {
    if (!s_next_disc.path) return;
    const bool setup = s_next_disc.view == VIEW_SETUP_WIZARD;
    if (s_content_import) {
        /* Behind a font import, which has its line on its own page only. */
        if (s_content_import->font &&
            (setup ? player_app_content_flow_current(app, s_next_disc.view, s_next_disc.step,
                                                     s_next_disc.flow_serial)
                   : player_view_is_library(app->active_view))) {
            player_app_content_import_progress(app, false, -1);
        }
        return;
    }
    const PlayerImportPlace place = player_app_content_import_place(
        app, s_next_disc.view, s_next_disc.step, s_next_disc.flow_serial);
    if (place == PLAYER_IMPORT_WAITS) return;
    player_app_content_import_line_end(app, false, setup, place == PLAYER_IMPORT_LEFT);
    char *path = s_next_disc.path;
    s_next_disc.path = NULL;
    if (place == PLAYER_IMPORT_OPENS) {
        player_take_picked_file(app, path);
    } else {
        player_app_pick_dropped(app, PLAYER_PICK_DISC, "the screen that asked for it was left");
    }
    SDL_free(path);
}

/* The copy goes on while the player opens other pages (#5923). Only leaving the setup, or the page
   of a font import, ends it, and that page then says so. Fonts that waited for a disc's copy were
   promised on the fonts page and may start on any other, so they go on to their end. */
static void content_import_poll(PlayerApp *app) {
    PlayerContentImport *job = s_content_import;
    const bool cancel = app->content_import_cancel_requested;
    app->content_import_cancel_requested = false;
    const bool dropped = cancel && s_next_disc.path;
    if (dropped) {
        /* The line stood for the disc that waits, too. */
        player_app_content_import_line_end(app, false, s_next_disc.view == VIEW_SETUP_WIZARD, false);
        SDL_free(s_next_disc.path);
        memset(&s_next_disc, 0, sizeof(s_next_disc));
    }
    if (!job) return;
    if (cancel && !(dropped && job->font)) SDL_SetAtomicInt(&job->cancelled, 1);
    const bool current = player_app_content_flow_current(app, job->origin, job->wizard_step,
                                                         job->flow_serial);
    const bool setup = job->origin == VIEW_SETUP_WIZARD;
    const bool left = !current && (job->font ? !job->waited : setup || job->program_files);
    if (left) SDL_SetAtomicInt(&job->cancelled, 1);
    const bool cancelled = content_import_cancelled(job);
    const bool done = SDL_GetAtomicInt(&job->state) == CONTENT_IMPORT_DONE;
    /* A cancelled copy that makes room for the next disc keeps the line, without its percent. */
    if (done || (cancelled && !s_next_disc.path)) {
        if (job->line_shown) player_app_content_import_line_end(app, job->font, setup, left);
        job->line_shown = false;
        if (cancel) player_app_content_import_end(app, true);
    } else if (current || (!left && (job->font || player_view_is_library(app->active_view)))) {
        player_app_content_import_progress(app, job->font,
                                           cancelled ? -1 : SDL_GetAtomicInt(&job->percent));
        job->line_shown = true;
    }
    if (!done) return;
    /* What is ready is reported once the removal's card is gone. */
    if (player_app_removal_running(app)) return;
    SDL_WaitThread(job->thread, NULL);
    s_content_import = NULL;
    app->disc_copy_running = false;
    app->content_import_notice[0] = '\0';
    if (job->program_files) {
        printf("[PLAYER] Chosen program files: %d of %d added%s.\n", job->program_result.placed,
               job->program_files->picked, job->program_result.stopped ? ", stopped" : "");
        player_app_input_files_done(app, &job->program_result, current);
        content_import_release(job);
        return;
    }
    if (!cancelled && !job->font) {
        s_import_ready = job;
        return;
    }
    if ((current || (job->font && job->waited)) && !content_import_cancelled(job)) {
        if (job->font) {
            player_ui_test_report_pick_taken("fonts");
            (void)player_app_note_font_import(app, job->ok ? &job->font_result : NULL, job->error);
        } else if (!app->wizard.is_extracting && !app->psn_conversion_active) {
            if (job->ok) {
                app->pending_content_import = job->lease;
                job->lease = NULL;
                snprintf(app->pending_content_path, sizeof(app->pending_content_path), "%s", job->path);
                memset(&app->inspecting_game, 0, sizeof(app->inspecting_game));
                player_inspect_picked_file(app, job->path);
                player_app_content_import_inspected(app);
            } else {
                content_import_refused(app, false, job->error);
            }
        }
    }
    if (job->lease) {
        app->declined_content_import = job->lease;
        job->lease = NULL;
    }
    content_import_release(job);
    player_app_clean_imports(app);   /* a removal during the copy waited for it (#5922) */
}

/* The copied disc's card, or why it can't be used. Not while another disc is being picked: that
   one may take its place. */
static void content_import_show_ready(PlayerApp *app, bool picker_open) {
    PlayerContentImport *job = s_import_ready;
    if (!job || picker_open || player_app_removal_running(app)) return;
    const PlayerImportPlace place = player_app_content_import_place(
        app, job->origin, job->wizard_step, job->flow_serial);
    if (place == PLAYER_IMPORT_WAITS) return;
    s_import_ready = NULL;
    if (place == PLAYER_IMPORT_LEFT) {
        player_app_content_import_line_end(app, false, true, true);
    } else if (job->ok) {
        app->pending_content_import = job->lease;
        job->lease = NULL;
        snprintf(app->pending_content_path, sizeof(app->pending_content_path), "%s", job->path);
        memset(&app->inspecting_game, 0, sizeof(app->inspecting_game));
        player_inspect_picked_file(app, job->path);
        GameRecord *game = &app->inspecting_game;
        if (!strcmp(game->iso_path, job->path) || !strcmp(game->source_image_path, job->path))
            snprintf(game->document_name, sizeof(game->document_name), "%s", job->document_name);
        player_app_content_import_inspected(app);
    } else {
        content_import_refused(app, false, job->error);
    }
    content_import_release(job);
    player_app_clean_imports(app);   /* a removal during the copy waited for it (#5922) */
}

/* SDL dialogs may call back off the main thread. Transfer a whole picked
 * path, including encoded URIs longer than any local pathname. */
static void *s_disc_pick;
/* The font pick had to wait for another copy; the main thread's own (#5923). */
static char s_pick_allocation_failed;

/* The disc picker's reply with the number of the request it answers (player_app_pick_begin),
   which the dialog's callback gets as its userdata. The lock makes the check of the newest
   request's number and the hand-over of the reply one step, so a callback of an older request,
   however late, never takes the slot of a newer request's reply. */
typedef struct {
    unsigned serial;
    bool failed;   /* the picker could not open (#5055): path holds SDL's reason */
    bool cancelled; /* it was closed with nothing chosen */
    bool folder;
    size_t count;
    char path[]; /* all names, each with its own terminator */
} PlayerPickedDisc;
static SDL_SpinLock s_disc_pick_lock;
static unsigned s_disc_pick_latest;
static unsigned s_disc_pick_failed_serial;
/* From the request until its reply is taken; the main thread's own (#5923). */
static bool s_disc_picker_open;

/* SDL owns the list until the callback returns. NULL means a picker error. */
static void player_queue_picked_disc(unsigned serial, const char *const *files, bool folder) {
    const bool failed = !files;
    const bool cancelled = files && !files[0];
    const char *error[] = {SDL_GetError(), NULL};
    if (failed) files = error;
    size_t count = 0, size = sizeof(PlayerPickedDisc) + 1;
    while (files[count]) {
        size_t length = strlen(files[count++]);
        if (length >= SIZE_MAX - size) {
            size = 0;
            break;
        }
        size += length + 1;
    }
    PlayerPickedDisc *copy = size ? malloc(size) : NULL;
    if (copy) {
        copy->serial = serial;
        copy->failed = failed;
        copy->cancelled = cancelled;
        copy->count = count;
        copy->folder = folder;
        char *next = copy->path;
        for (size_t i = 0; i < count; i++) {
            size_t n = strlen(files[i]) + 1;
            memcpy(next, files[i], n);
            next += n;
        }
        *next = 0;
    }
    SDL_LockSpinlock(&s_disc_pick_lock);
    const bool current = serial == s_disc_pick_latest;
    void *old = NULL;
    if (current) {
        if (!copy) s_disc_pick_failed_serial = serial;
        old = SDL_SetAtomicPointer(&s_disc_pick, copy ? (void *)copy
                                                      : (void *)&s_pick_allocation_failed);
    }
    SDL_UnlockSpinlock(&s_disc_pick_lock);
    if (!current) {
        free(copy);
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late disc picker reply was not used (a newer "
                        "request replaced it).\n");
    } else if (old != &s_pick_allocation_failed) {
        free(old);
    }
}

static void SDLCALL on_file_dialog_callback(void *userdata, const char * const *filelist, int filter) {
    (void)filter;
    player_queue_picked_disc((unsigned)(uintptr_t)userdata, filelist, false);
}

static void SDLCALL on_game_folder(void *userdata, const char *const *files, int filter) {
    (void)filter;
    player_queue_picked_disc((unsigned)(uintptr_t)userdata, files, true);
}

static void player_start_collection(PlayerApp *app, const char *const *paths, size_t count) {
    app->walk_documents = player_host_walk_documents;
    if (!player_collection_start(app, paths, count)) {
        player_app_disc_picker_failed(app, NK_UI_STR(COLLECTION_STOP));
    }
}

/* An answer that came under the launcher's own question or card stays in its slot until that is
   closed: the question keeps its answer and the pick is used after it (#5909). */
static bool player_pick_waits(const PlayerUiNk *ui, const PlayerApp *app, PlayerPickKind kind) {
    return player_app_removal_running(app) || player_ui_nk_question_open(ui, app) ||
           player_app_pick_waits(app, kind);
}

static void player_take_disc_pick(const PlayerUiNk *ui, PlayerApp *app) {
    if (s_import_discard || player_app_removal_running(app) ||
        player_app_page_is_held(app) ||
        player_pick_waits(ui, app, PLAYER_PICK_DISC)) return;
    SDL_LockSpinlock(&s_disc_pick_lock);
    void *taken = SDL_SetAtomicPointer(&s_disc_pick, NULL);
    const unsigned failed_serial = s_disc_pick_failed_serial;
    SDL_UnlockSpinlock(&s_disc_pick_lock);
    if (!taken) return;
    s_disc_picker_open = false;
    const bool failed = taken == &s_pick_allocation_failed;
    PlayerPickedDisc *picked = failed ? NULL : (PlayerPickedDisc *)taken;
    /* Only the answer to the latest request, unless the player left the screen that asked. */
    if (!player_app_pick_accept(app, PLAYER_PICK_DISC, failed ? failed_serial : picked->serial,
                                player_ui_nk_nav_serial(ui))) {
        if (failed || (!picked->failed && !picked->cancelled)) player_app_note_disc_not_opened(app);
        free(picked);
        return;
    }
    if (failed) {
        content_import_refused(app, false, "Out of memory retaining the picked file.");
        return;
    }
    if (picked->cancelled) {
        free(picked);
        return;
    }
    if (picked->failed) {
        player_app_disc_picker_failed(app, picked->path);
        free(picked);
        return;
    }
    char *path = picked->path;
    if (picked->folder || picked->count > 1) {
        const char **paths = calloc(picked->count, sizeof(*paths));
        for (size_t i = 0; paths && i < picked->count; i++) {
            paths[i] = path;
            path += strlen(path) + 1;
        }
        player_start_collection(app, paths, picked->count);
        free(paths);
    } else if (player_stage_is_content_uri(path) || strlen(path) < NK_MAX_PATH) {
        content_import_pick_disc(app, path);
    } else if (!app->wizard.is_extracting && !app->psn_conversion_active) {
        player_show_picked_refusal(
            app, "DISC_PATH_TOO_LONG", "Disc not added",
            "The file is in a folder too deep for Nakagawa to read, so it wasn't added. Move it to "
            "a shorter path and choose it again.");
    }
    free(picked);
}

/* A single disc keeps its card. The worker resolves folders and mixed drops. */
static void player_open_next_dropped_disc(PlayerApp *app) {
    char path[NK_MAX_PATH];
    if (app->wizard.is_extracting || app->psn_conversion_active || s_content_import ||
        s_import_discard || player_app_page_is_held(app)) return;
    if (app->drop_active || app->drop_next >= app->drop_count || app->collection.work) return;
    size_t count = app->drop_count - app->drop_next;
    if (count > 1 || !player_collection_candidate(app->drop_paths[app->drop_next])) {
        const char **paths = malloc(count * sizeof(*paths));
        if (!paths) {
            app->drop_next = app->drop_count;
            player_app_disc_picker_failed(app, NK_UI_STR(COLLECTION_STOP));
            return;
        }
        for (size_t i = 0; i < count; i++) paths[i] = app->drop_paths[app->drop_next++];
        player_start_collection(app, paths, count);
        free(paths);
        return;
    }
    if (!player_app_drop_take(app, path, sizeof(path))) return;
    player_take_picked_file(app, path);
}

/* The nickname question is open, or a first launch is about to show it (#4650): the prompt and
   the editor that Settings opens, which its other fields share. What would put another screen
   under it waits: the developer log is not opened, and a dropped file or an import opens once
   it is answered. */
static bool player_nickname_question_open(PlayerApp *app, const PlayerUiNk *ui) {
    return player_ui_nk_nickname_open(ui) ||
           (player_ui_nk_view_active(ui, app) && player_app_nickname_prompt_visible(app));
}

/* Every way off the Controls page, whatever opens next, asks this first: it writes what is not
   on disk yet. False once when that fails: the page stays to say so. */
static bool player_leave_controls(PlayerApp *app) {
    return app->active_view != VIEW_CONTROLLER_SETTINGS ||
           input_settings_leave(&app->input_settings);
}

/* The end of a drop, whether SDL bracketed it with begin and complete or sent a lone file: a
   worker that owns the current game's files ignores it, as a dropped file always was then
   (nothing waits to open later). During build tools setup, and on a Controls page that stays
   to say it couldn't save, even the first image or a long-path refusal waits for the library.
   Over the nickname question they wait for its answer. */
static void player_finish_drop(PlayerApp *app, PlayerUiNk *ui) {
    /* No file came, or its files wait behind the ones that already do. A batch the Controls page
       kept back opens with this drop, which may leave the page. */
    const bool opens = player_app_drop_finish_paths(app);
    const bool kept_back = !opens && player_app_drop_kept_by_controls(app);
    if (!opens && !kept_back) return;
    if (app->active_view == VIEW_PREREQ_CONSENT || app->active_view == VIEW_PREREQ_PROGRESS) return;
    /* The source chooser invites drops. Only a review already in progress owns its files. */
    if (opens && app->collection.phase == PLAYER_COLLECTION_CHOOSE && app->drop_next < app->drop_count)
        player_collection_close(app);
    /* It waits for the library too while a game is removed (#5531) or saves are copied. */
    if (player_app_page_is_held(app)) return;
    if (app->wizard.is_extracting || app->psn_conversion_active) {
        player_app_drop_discard(app, "a game is being set up");
        return;
    }
    if (player_nickname_question_open(app, ui)) {
        app->drop_held = true;
        app->drop_held_view = app->active_view;
        return;
    }
    if (!player_leave_controls(app)) return;
    if (ui && player_ui_opening(ui)->welcome && app->drop_count > app->drop_next) {
        app->update_question_held = true;
        app->settings.welcome_done = true;
        (void)player_app_persist_settings(app);
        player_ui_opening(ui)->welcome = false;
    }
    player_app_drop_show_refusal(app);
    player_open_next_dropped_disc(app);
    /* No file of that batch is a disc image: the library says so. */
    if (kept_back && app->active_view == VIEW_CONTROLLER_SETTINGS &&
        app->drop_next >= app->drop_count) player_app_set_view(app, VIEW_LIBRARY);
}

/* Where a picker opens (player_app_picker_start_folder). SDL keeps reading
   the filters, and may read this, until the dialog's callback runs, so
   neither lives on the stack. */
static char s_picker_start[NK_MAX_PATH];

static const char *player_picker_start(const PlayerApp *app) {
    return player_app_picker_start_folder(app, s_picker_start, sizeof(s_picker_start))
        ? s_picker_start : NULL;
}

/* The request's number goes to the dialog as its userdata and comes back with the reply. 0: the
   picker is still open, or its reply waits, so no other one opens (#5923). */
static unsigned player_begin_disc_pick(PlayerApp *app, const PlayerUiNk *ui) {
    if (s_disc_picker_open && player_ui_nk_host() == NK_HOST_ANDROID) {
        player_app_pick_ask_again(app, PLAYER_PICK_DISC, player_ui_nk_nav_serial(ui));
        return 0u;
    }
    s_disc_picker_open = true;
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_DISC, player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_disc_pick_lock);
    s_disc_pick_latest = serial;
    void *older = SDL_SetAtomicPointer(&s_disc_pick, NULL);   /* an older request's reply */
    SDL_UnlockSpinlock(&s_disc_pick_lock);
    if (older) {
        if (older != &s_pick_allocation_failed) free(older);
        player_app_pick_dropped(app, PLAYER_PICK_DISC, "a newer request replaced it");
    }
    return serial;
}

static void trigger_file_picker(SDL_Window *window, PlayerApp *app, unsigned serial, bool folder) {
    player_host_show_picker(folder ? PLAYER_HOST_PICK_GAMES : PLAYER_HOST_PICK_DISC,
                            window, player_picker_start(app),
                            folder ? on_game_folder : on_file_dialog_callback, (void *)(uintptr_t)serial);
}

/* On a desktop a picked PGF identifies the folder; a provider pick is a set
 * of documents, every one of which is imported (#4031). The whole list is
 * queued, as one PlayerFontPick, beside the reply that says which request it
 * answers (NULL when memory ran out for it). */
static PlayerPickReply s_font_reply;
static PlayerFontPick *s_font_pick;
static SDL_SpinLock s_font_reply_lock;

static void on_font_files_dialog_callback(void *userdata, const char *const *filelist, int filter) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    PlayerPickReplyState state = PLAYER_PICK_REPLY_PICKED;
    const char *reason = NULL;
    PlayerFontPick *pick = NULL;
    (void)filter;
    if (!filelist) {
        state = PLAYER_PICK_REPLY_FAILED;
        reason = SDL_GetError();
    } else if (!filelist[0]) {
        state = PLAYER_PICK_REPLY_CANCELLED;
    } else {
        pick = player_font_pick_from_list(filelist);
    }
    SDL_LockSpinlock(&s_font_reply_lock);
    const bool kept = player_pick_reply_put(&s_font_reply, serial, state, reason);
    if (kept) {
        PlayerFontPick *old = s_font_pick;
        s_font_pick = pick;
        pick = old;
    }
    SDL_UnlockSpinlock(&s_font_reply_lock);
    player_font_pick_free(pick);
    if (!kept) {
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late font picker reply was not used (a newer "
                        "request replaced it).\n");
    }
}

static unsigned player_begin_font_pick(PlayerApp *app, const PlayerUiNk *ui) {
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_FONTS, player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_font_reply_lock);
    const bool older = player_pick_reply_begin(&s_font_reply, serial);
    PlayerFontPick *pick = s_font_pick;
    s_font_pick = NULL;
    SDL_UnlockSpinlock(&s_font_reply_lock);
    player_font_pick_free(pick);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_FONTS, "a newer request replaced it");
    return serial;
}

/* Drops the reply in the slot, with its list. */
static void player_drop_font_reply(void) {
    SDL_LockSpinlock(&s_font_reply_lock);
    (void)player_pick_reply_take(&s_font_reply, NULL, NULL, 0u);
    PlayerFontPick *pick = s_font_pick;
    s_font_pick = NULL;
    SDL_UnlockSpinlock(&s_font_reply_lock);
    player_font_pick_free(pick);
}

static void player_take_font_pick(const PlayerUiNk *ui, PlayerApp *app) {
    const unsigned nav_serial = player_ui_nk_nav_serial(ui);
    char reason[sizeof(s_font_reply.error)];
    unsigned serial = 0u;
    /* As a disc's: an answer under the launcher's own question or card waits for that to close. */
    if (player_pick_waits(ui, app, PLAYER_PICK_FONTS)) return;
    if (s_content_import) {
        /* Fonts chosen while a disc or other fonts are copied are added when that has ended.
           Whether the choice counts is settled now, while its page can still be asked: the
           player may be on any page by the time the copy ends. A picker that was closed or
           could not open is no choice, and waits for the copy as it is. */
        SDL_LockSpinlock(&s_font_reply_lock);
        const bool picked = s_font_reply.state == PLAYER_PICK_REPLY_PICKED;
        serial = s_font_reply.serial;
        SDL_UnlockSpinlock(&s_font_reply_lock);
        if (picked) {
            const bool first_wait = !app->pick_ticket[PLAYER_PICK_FONTS].held;
            if (!player_app_pick_hold(app, PLAYER_PICK_FONTS, serial, nav_serial))
                player_drop_font_reply();
            else if (first_wait && !s_content_import->font)
                player_app_note_fonts_wait(app);
        }
        return;
    }
    SDL_LockSpinlock(&s_font_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_font_reply, &serial, reason,
                                                              sizeof(reason));
    PlayerFontPick *pick = s_font_pick;
    s_font_pick = NULL;
    SDL_UnlockSpinlock(&s_font_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
    /* Only the answer to the latest request, while the screen that asked is showing, or one
       that was accepted there and had to wait for a copy. */
    const bool waited = app->pick_ticket[PLAYER_PICK_FONTS].held;
    if (!player_app_pick_accept(app, PLAYER_PICK_FONTS, serial, nav_serial)) {
        player_font_pick_free(pick);
        return;
    }
    if (state == PLAYER_PICK_REPLY_FAILED) {
        player_app_font_picker_failed(app, reason);
        return;
    }
    if (state != PLAYER_PICK_REPLY_PICKED) return;
    if (!pick) {
        content_import_refused(app, true, "Out of memory retaining the picked fonts.");
        return;
    }
    char folder[NK_MAX_PATH];
    if (player_stage_is_content_uri(pick->paths[0])) {
        content_import_start(app, NULL, pick);
        if (s_content_import) s_content_import->waited = waited;
        return;
    } else if (player_path_parent_folder(pick->paths[0], folder, sizeof(folder))) {
        player_ui_test_report_pick_taken("fonts");
        player_app_remember_picker_folder(app, folder, true);
        (void)player_app_fonts_import_folder(app, folder);
    } else {
        content_import_refused(app, true, "The picked font file's folder could not be read.");
    }
    player_font_pick_free(pick);
}

static void trigger_font_folder_picker(SDL_Window *window, PlayerApp *app, unsigned serial) {
    player_host_show_picker(PLAYER_HOST_PICK_FONTS, window, player_picker_start(app),
                            on_font_files_dialog_callback, (void *)(uintptr_t)serial);
}

/* A folder picker's answer: SDL may call the picker's callback on another thread, so
   the folder waits here and player_frame_requests takes it on the main thread.
   state: 1 a folder was picked, 2 cancelled, 3 the picker failed, 4 the picked
   folder's path is too long to hold. */
typedef struct {
    char path[NK_MAX_PATH];
    char error[256];
    SDL_AtomicInt state;
} PlayerFolderPick;

/* Saves > Add a save (#1883), handed to the Saves dialog. The request's number
   (player_app_pick_begin) comes back with the reply, as with Choose APK below: the page can be
   left and another game's Add a save pressed while the first dialog is still open (#4824). */
static PlayerPickReply s_save_reply;
static SDL_SpinLock s_save_reply_lock;
/* Only the player thread owns the request. A document provider may finish
   after Back or after the same title's Saves card has been reopened. */
static uint64_t s_save_sequence;
static uint64_t s_save_request;
static bool s_save_prepared;
/* A title's Enhanced page > Texture pack folder. */
static PlayerFolderPick s_texpack_pick;

static void on_folder_pick_dialog_callback(void *userdata, const char *const *filelist,
                                           int filter) {
    PlayerFolderPick *pick = (PlayerFolderPick *)userdata;
    (void)filter;
    if (!filelist) {
        (void)snprintf(pick->error, sizeof(pick->error), "%s", SDL_GetError());
        SDL_SetAtomicInt(&pick->state, 3);
    } else if (!filelist[0]) {
        SDL_SetAtomicInt(&pick->state, 2);
    } else if (strlen(filelist[0]) >= sizeof(pick->path)) {
        SDL_SetAtomicInt(&pick->state, 4);
    } else {
        (void)snprintf(pick->path, sizeof(pick->path), "%s", filelist[0]);
        SDL_SetAtomicInt(&pick->state, 1);
    }
}

static void trigger_folder_picker(PlayerHostPick what, PlayerFolderPick *pick,
                                  SDL_Window *window, PlayerApp *app) {
    SDL_SetAtomicInt(&pick->state, 0);
    player_host_show_picker(what, window, player_picker_start(app),
                            on_folder_pick_dialog_callback, pick);
}

static void SDLCALL on_save_dialog_callback(void *userdata, const char *const *filelist,
                                            int filter) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    PlayerPickReplyState state = PLAYER_PICK_REPLY_PICKED;
    const char *text = NULL;
    (void)filter;
    if (!filelist) {
        state = PLAYER_PICK_REPLY_FAILED;
        text = SDL_GetError();
    } else if (!filelist[0]) {
        state = PLAYER_PICK_REPLY_CANCELLED;
    } else if (strlen(filelist[0]) >= sizeof(s_save_reply.path)) {
        state = PLAYER_PICK_REPLY_TOO_LONG;
    } else {
        text = filelist[0];
    }
    SDL_LockSpinlock(&s_save_reply_lock);
    const bool kept = player_pick_reply_put(&s_save_reply, serial, state, text);
    SDL_UnlockSpinlock(&s_save_reply_lock);
    if (!kept) {
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late save picker reply was not used (a newer "
                        "request replaced it).\n");
    }
}

static unsigned player_begin_save_pick(PlayerApp *app, const PlayerUiNk *ui) {
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_SAVE, player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_save_reply_lock);
    const bool older = player_pick_reply_begin(&s_save_reply, serial);
    SDL_UnlockSpinlock(&s_save_reply_lock);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_SAVE, "a newer request replaced it");
    return serial;
}

static void trigger_save_folder_picker(SDL_Window *window, PlayerApp *app, unsigned serial) {
    player_host_show_picker(PLAYER_HOST_PICK_SAVE, window, player_picker_start(app),
                            on_save_dialog_callback, (void *)(uintptr_t)serial);
}

static void trigger_texpack_folder_picker(SDL_Window *window, PlayerApp *app) {
    trigger_folder_picker(PLAYER_HOST_PICK_TEXPACK, &s_texpack_pick, window, app);
}

static void player_take_texpack_folder_pick(PlayerApp *app) {
    int state = SDL_GetAtomicInt(&s_texpack_pick.state);
    if (state == 0) return;
    SDL_SetAtomicInt(&s_texpack_pick.state, 0);
    if (state != 1) player_app_cancel_texpack_pick(app);
    if (state == 1) {
        /* Read and refused with its reason, or stored for the game the dialog was opened for. */
        (void)player_app_take_texpack_pick(app, s_texpack_pick.path);
    } else if (state == 3) {
        fprintf(stderr, "[PLAYER] The folder picker could not open: %s\n", s_texpack_pick.error);
        player_app_set_error_with_details(
            app, "TEXTURE_PACK_PICKER_FAILED", "The folder picker didn't open",
            "Nakagawa couldn't show a folder picker, so no texture pack was chosen.",
            s_texpack_pick.error, "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY
                                                                        : app->active_view);
    } else if (state == 4) {
        player_app_set_error(
            app, "TEXTURE_PACK_PICKER_FAILED", "Texture pack not used",
            "The folder is too deep for Nakagawa to read, so no texture pack was chosen. Move it "
            "to a shorter path and choose it again.",
            "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    }
}

/* Build for Android > Choose APK (#3956): one file. The request's number (player_app_pick_begin)
   is the dialog's userdata and comes back with the reply (player_pick_reply_put). */
static PlayerPickReply s_apk_reply;
static SDL_SpinLock s_apk_reply_lock;
static PlayerPickReply s_disc_list_reply;
static SDL_SpinLock s_disc_list_lock;

static bool player_single_file_reply(PlayerPickReply *reply, SDL_SpinLock *lock,
                                     void *userdata, const char *const *filelist) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    PlayerPickReplyState state = PLAYER_PICK_REPLY_PICKED;
    const char *text = NULL;
    if (!filelist) {
        state = PLAYER_PICK_REPLY_FAILED;
        text = SDL_GetError();
    } else if (!filelist[0]) {
        state = PLAYER_PICK_REPLY_CANCELLED;
    } else if (strlen(filelist[0]) >= sizeof(reply->path)) {
        state = PLAYER_PICK_REPLY_TOO_LONG;
    } else {
        text = filelist[0];
    }
    SDL_LockSpinlock(lock);
    const bool kept = player_pick_reply_put(reply, serial, state, text);
    SDL_UnlockSpinlock(lock);
    return kept;
}

static void SDLCALL on_disc_list_dialog(void *userdata, const char *const *files, int filter) {
    (void)filter;
    if (!player_single_file_reply(&s_disc_list_reply, &s_disc_list_lock, userdata, files)) {
        player_app_pick_dropped(NULL, PLAYER_PICK_DISC_LIST, "a newer request replaced it");
    }
}

static void player_take_disc_list(const PlayerUiNk *ui, PlayerApp *app) {
    unsigned serial;
    char path[NK_MAX_PATH];
    if (player_pick_waits(ui, app, PLAYER_PICK_DISC_LIST)) return;
    SDL_LockSpinlock(&s_disc_list_lock);
    PlayerPickReplyState state = player_pick_reply_take(&s_disc_list_reply, &serial, path,
                                                        sizeof(path));
    SDL_UnlockSpinlock(&s_disc_list_lock);
    if (state == PLAYER_PICK_REPLY_NONE ||
        !player_app_pick_accept(app, PLAYER_PICK_DISC_LIST, serial, player_ui_nk_nav_serial(ui))) return;
    if (state == PLAYER_PICK_REPLY_PICKED) {
        player_app_disc_list_change(app, path);
    } else if (state == PLAYER_PICK_REPLY_FAILED || state == PLAYER_PICK_REPLY_TOO_LONG) {
        snprintf(app->disc_list_note, sizeof(app->disc_list_note), "%s",
                 state == PLAYER_PICK_REPLY_FAILED ? NK_UI_STR(ANDROID_FILE_PICKER_BODY)
                                                   : NK_UI_STR(ANDROID_FILE_TOO_LONG_BODY));
    }
}

static void SDLCALL on_apk_dialog_callback(void *userdata, const char *const *filelist,
                                           int filter) {
    (void)filter;
    if (!player_single_file_reply(&s_apk_reply, &s_apk_reply_lock, userdata, filelist)) {
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late APK file picker reply was not used (a newer "
                        "request replaced it).\n");
    }
}

static unsigned player_begin_apk_pick(PlayerApp *app, const PlayerUiNk *ui) {
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_APK, player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_apk_reply_lock);
    const bool older = player_pick_reply_begin(&s_apk_reply, serial);
    SDL_UnlockSpinlock(&s_apk_reply_lock);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_APK, "a newer request replaced it");
    return serial;
}

static void trigger_apk_picker(SDL_Window *window, PlayerApp *app, unsigned serial) {
    player_host_show_picker(PLAYER_HOST_PICK_APK, window, player_picker_start(app),
                            on_apk_dialog_callback, (void *)(uintptr_t)serial);
}

static void player_take_apk_pick(const PlayerUiNk *ui, PlayerApp *app) {
    char text[NK_MAX_PATH];
    unsigned serial = 0u;
    if (player_pick_waits(ui, app, PLAYER_PICK_APK)) return;
    SDL_LockSpinlock(&s_apk_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_apk_reply, &serial, text,
                                                              sizeof(text));
    SDL_UnlockSpinlock(&s_apk_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
    /* A reply (or its picker error) counts only for the latest Choose APK, in the dialog that
       asked. */
    if (!player_app_pick_accept(app, PLAYER_PICK_APK, serial, player_ui_nk_nav_serial(ui))) return;
    if (state == PLAYER_PICK_REPLY_PICKED) {
        (void)snprintf(app->android_export.apk_path, sizeof(app->android_export.apk_path), "%s",
                       text);
        app->android_export.apk_pick_ready = true;
    } else if (state == PLAYER_PICK_REPLY_FAILED) {
        fprintf(stderr, "[PLAYER] The file picker could not open: %s\n", text);
        player_app_set_error_with_details(
            app, "ANDROID_APK_PICKER_FAILED", "The file picker didn't open",
            "Nakagawa couldn't show a file picker, so no APK was chosen. Try again; if it "
            "keeps happening, copy the details and report it.",
            text, "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    } else if (state == PLAYER_PICK_REPLY_TOO_LONG) {
        player_app_set_error(
            app, "ANDROID_APK_PICKER_FAILED", "APK not chosen",
            "The APK's folder is too deep for Nakagawa to read. Move it to a shorter path, such as "
            "your Desktop, and choose it again.",
            "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    }
}

/* An Android game's page > Choose exported file (#4212): Android's file picker, the question
   "Add this game build?", and after Add a worker that copies the picked document and unpacks it into
   the package inbox for that game. The request's number (player_app_pick_begin) is the dialog's
   userdata and comes back with the reply, as with Choose APK, so a late or replaced reply is
   dropped. */
static PlayerPickReply s_android_file_reply;
static SDL_SpinLock s_android_file_reply_lock;

static void SDLCALL on_android_file_dialog_callback(void *userdata, const char *const *filelist,
                                                    int filter) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    PlayerPickReplyState state = PLAYER_PICK_REPLY_PICKED;
    const char *text = NULL;
    (void)filter;
    if (!filelist) {
        state = PLAYER_PICK_REPLY_FAILED;
        text = SDL_GetError();
    } else if (!filelist[0]) {
        state = PLAYER_PICK_REPLY_CANCELLED;
    } else if (strlen(filelist[0]) >= sizeof(s_android_file_reply.path)) {
        state = PLAYER_PICK_REPLY_TOO_LONG;
    } else {
        text = filelist[0];
    }
    SDL_LockSpinlock(&s_android_file_reply_lock);
    const bool kept = player_pick_reply_put(&s_android_file_reply, serial, state, text);
    SDL_UnlockSpinlock(&s_android_file_reply_lock);
    if (!kept) {
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late exported file picker reply was not used (a "
                        "newer request replaced it).\n");
    }
}

/* 0: the picker is still open, or its reply waits, so no other one opens (#5923). */
static unsigned player_begin_android_file_pick(PlayerApp *app, const PlayerUiNk *ui) {
    SDL_LockSpinlock(&s_android_file_reply_lock);
    const bool open = s_android_file_reply.open;
    SDL_UnlockSpinlock(&s_android_file_reply_lock);
    if (open) {
        player_app_pick_ask_again(app, PLAYER_PICK_ANDROID_FILE, player_ui_nk_nav_serial(ui));
        return 0u;
    }
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_ANDROID_FILE,
                                            player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_android_file_reply_lock);
    const bool older = player_pick_reply_begin(&s_android_file_reply, serial);
    SDL_UnlockSpinlock(&s_android_file_reply_lock);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_ANDROID_FILE, "a newer request replaced it");
    return serial;
}

static void trigger_android_file_picker(SDL_Window *window, PlayerApp *app, unsigned serial) {
    player_host_show_picker(PLAYER_HOST_PICK_ANDROID_FILE, window, player_picker_start(app),
                            on_android_file_dialog_callback, (void *)(uintptr_t)serial);
}

/* Choose files (#4871): Android's picker of several files, for the decrypted program files a game
   needs. The request's number is the dialog's userdata and comes back with the whole list, as one
   PlayerPickReply. */
static PlayerPickReply s_input_files_reply;
static SDL_SpinLock s_input_files_reply_lock;

static void SDLCALL on_input_files_dialog_callback(void *userdata, const char *const *filelist,
                                                   int filter) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    const char *error = !filelist ? SDL_GetError() : NULL;
    PlayerFontPick *files = filelist && filelist[0] ? player_font_pick_from_list(filelist) : NULL;
    bool kept;
    (void)filter;
    SDL_LockSpinlock(&s_input_files_reply_lock);
    if (files) {
        kept = player_pick_reply_put_files(&s_input_files_reply, serial, files);
    } else if (filelist && !filelist[0]) {
        kept = player_pick_reply_put(&s_input_files_reply, serial, PLAYER_PICK_REPLY_CANCELLED, NULL);
    } else {
        kept = player_pick_reply_put(&s_input_files_reply, serial, PLAYER_PICK_REPLY_FAILED,
                                     error ? error : "Out of memory retaining the picked files.");
    }
    SDL_UnlockSpinlock(&s_input_files_reply_lock);
    if (!kept) {
        player_font_pick_free(files);
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late program file picker reply was not used (a "
                        "newer request replaced it).\n");
    }
}

/* 0 while its picker is open or its answer waits, as for the other two pickers (#5923). */
static unsigned player_begin_input_files_pick(PlayerApp *app, const PlayerUiNk *ui) {
    SDL_LockSpinlock(&s_input_files_reply_lock);
    const bool open = s_input_files_reply.open;
    SDL_UnlockSpinlock(&s_input_files_reply_lock);
    if (open) {
        player_app_pick_ask_again(app, PLAYER_PICK_INPUT_FILES, player_ui_nk_nav_serial(ui));
        return 0u;
    }
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_INPUT_FILES, player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_input_files_reply_lock);
    const bool older = player_pick_reply_begin(&s_input_files_reply, serial);
    SDL_UnlockSpinlock(&s_input_files_reply_lock);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_INPUT_FILES, "a newer request replaced it");
    return serial;
}

static void player_take_input_files_pick(PlayerApp *app, unsigned nav_serial) {
    char text[NK_MAX_PATH];
    unsigned serial = 0u;
    if (s_content_import || player_app_removal_running(app)) return;
    SDL_LockSpinlock(&s_input_files_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_input_files_reply, &serial, text,
                                                              sizeof(text));
    PlayerFontPick *files = player_pick_reply_take_files(&s_input_files_reply);
    SDL_UnlockSpinlock(&s_input_files_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
    if (!player_app_pick_accept(app, PLAYER_PICK_INPUT_FILES, serial, nav_serial)) {
        player_font_pick_free(files);
    } else if (files) {
        content_import_start_program_files(app, files);
    } else if (state == PLAYER_PICK_REPLY_FAILED) {
        fprintf(stderr, "[PLAYER] The file picker could not open: %s\n", text);
        player_app_set_error_with_details(
            app, "DISC_PICKER_FAILED", NK_UI_STR(ANDROID_FILE_PICKER_TITLE),
            NK_UI_STR(ANDROID_FILE_PICKER_BODY), text, "Back",
            app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    }
}

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt state;      /* PlayerContentImportState, as the disc import's */
    SDL_AtomicInt cancelled;
    SDL_AtomicInt percent;
    bool ok;
    char uri[NK_MAX_PATH];
    char disc_id[NK_MAX_DISC_ID_LEN];
    char inbox[NK_MAX_PATH];
    char dir[NK_MAX_PATH];
    char stamp[65];           /* the build it unpacked */
    char error[256];
} PlayerAndroidFileWork;

/* Only the main thread owns the pointer; the worker owns the rest until it publishes DONE. */
static PlayerAndroidFileWork *s_android_file;
/* Why the last exported file was not added, until its card can open. */
static char s_android_file_failure[256];

static bool android_file_work_cancelled(void *ctx) {
    return SDL_GetAtomicInt(&((PlayerAndroidFileWork *)ctx)->cancelled) != 0;
}

static void android_file_work_progress(void *ctx, uint64_t copied, int64_t expected) {
    PlayerAndroidFileWork *work = (PlayerAndroidFileWork *)ctx;
    if (expected > 0) {
        SDL_SetAtomicInt(&work->percent, copied >= (uint64_t)expected
                                             ? 100 : (int)(copied * 100u / (uint64_t)expected));
    }
}

/* The copy: the host's reader of a content:// document (or, for the UI test, a file path). */
static bool android_file_copy(const char *source, const char *dest_dir,
                              const PlayerStageImportOptions *options, char *error,
                              size_t error_size) {
    return player_host_import_content_uri(source, dest_dir, false, *options, NULL, 0u, NULL, NULL,
                                          0u, error, error_size);
}

static int SDLCALL android_file_worker(void *ctx) {
    PlayerAndroidFileWork *work = (PlayerAndroidFileWork *)ctx;
    PlayerAndroidFileJob job = {
        .source = work->uri,
        .disc_id = work->disc_id,
        .inbox = work->inbox,
        .dest_dir = work->dir,
        .copy = android_file_copy,
        .unpack = nk_title_manifest_unpack_android_file,
        .stamp = work->stamp,
        .cancelled = android_file_work_cancelled,
        .progress = android_file_work_progress,
        .ctx = work,
    };
    work->ok = player_android_file_run(&job, work->error, sizeof(work->error));
    if (!SDL_CompareAndSwapAtomicInt(&work->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_DONE)) {
        free(work);
    }
    return 0;
}

static void android_file_refused(PlayerApp *app, const char *sentence) {
    char message[512];
    (void)snprintf(message, sizeof(message), "%s %s", sentence,
                   NK_UI_STR(ANDROID_FILE_NOTHING_ADDED));
    fprintf(stderr, "[PLAYER] ANDROID_FILE_FAILED: %s\n", sentence);
    player_app_set_error(app, "ANDROID_FILE_FAILED", NK_UI_STR(ANDROID_FILE_REFUSED_TITLE),
                         message, "Back",
                         app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
}

/* The picked document, for the game the page asked for (app->android_file.disc_id). */
static void android_file_start(PlayerApp *app, const char *uri) {
    const char *inbox = nk_platform_android_package_inbox();
    if (!inbox) inbox = player_ui_test_package_inbox();
    if (s_android_file || app->android_file.busy) return;
    if (!inbox || !inbox[0]) {
        android_file_refused(app, NK_UI_STR(ANDROID_FILE_NO_INBOX));
        return;
    }
    PlayerAndroidFileWork *work = (PlayerAndroidFileWork *)calloc(1, sizeof(*work));
    if (!work) {
        android_file_refused(app, NK_UI_STR(ANDROID_FILE_NO_MEMORY));
        return;
    }
    if (!player_stage_android_file_inbox(work->dir, sizeof(work->dir)) ||
        strlen(inbox) >= sizeof(work->inbox) || strlen(uri) >= sizeof(work->uri)) {
        free(work);
        android_file_refused(app, NK_UI_STR(ANDROID_FILE_NO_FOLDER));
        return;
    }
    memcpy(work->uri, uri, strlen(uri) + 1u);
    memcpy(work->inbox, inbox, strlen(inbox) + 1u);
    (void)snprintf(work->disc_id, sizeof(work->disc_id), "%s", app->android_file.disc_id);
    SDL_SetAtomicInt(&work->percent, -1);
    work->thread = SDL_CreateThread(android_file_worker, "android-file", work);
    if (!work->thread) {
        free(work);
        android_file_refused(app, NK_UI_STR(ANDROID_FILE_NOT_STARTED));
        return;
    }
    s_android_file = work;
    player_app_android_file_begin(app);
}

/* Leaving the page now would lose a pick (#5923): a copy ends with it, or the disc picker's answer
   counts for it only. */
static bool content_import_needs_page(const PlayerApp *app) {
    const PlayerContentImport *job = s_content_import ? s_content_import : s_import_ready;
    if (s_disc_picker_open) return true;
    if (job && !job->waited && (job->font || job->origin == VIEW_SETUP_WIZARD) &&
        player_app_content_flow_current(app, job->origin, job->wizard_step, job->flow_serial)) {
        return true;
    }
    return s_next_disc.path && s_next_disc.view == VIEW_SETUP_WIZARD &&
           player_app_content_flow_current(app, s_next_disc.view, s_next_disc.step,
                                           s_next_disc.flow_serial);
}

/* Its card opens on whatever page the player is by then (#5923), once it hides no other card or
   question and ends no other import. */
static void android_file_show_failure(PlayerApp *app) {
    if (!s_android_file_failure[0] || content_import_needs_page(app) ||
        !player_app_failure_may_open(app)) return;
    android_file_refused(app, s_android_file_failure);
    s_android_file_failure[0] = '\0';
}

static void android_file_poll(PlayerApp *app, unsigned nav_serial) {
    PlayerAndroidFileWork *work = s_android_file;
    player_app_android_file_page(app, nav_serial);
    if (!work) return;
    if (SDL_GetAtomicInt(&work->state) != CONTENT_IMPORT_DONE) {
        player_app_android_file_progress(app, SDL_GetAtomicInt(&work->percent));
        return;
    }
    SDL_WaitThread(work->thread, NULL);
    s_android_file = NULL;
    const bool cancelled = SDL_GetAtomicInt(&work->cancelled) != 0;
    player_app_android_file_end(app, work->ok && !cancelled);
    player_app_android_file_remember_yes(app, work->stamp);
    if (work->ok) {
        printf("[PLAYER] Exported file unpacked into the package inbox.\n");
    } else if (!cancelled) {
        (void)snprintf(s_android_file_failure, sizeof(s_android_file_failure), "%s",
                       work->error[0] ? work->error : NK_UI_STR(ANDROID_FILE_UNREADABLE));
    } else {
        fprintf(stderr, "[PLAYER] ANDROID_FILE_FAILED: %s\n", work->error);
    }
    free(work);
}

static void android_file_shutdown(void) {
    PlayerAndroidFileWork *work = s_android_file;
    if (!work) return;
    SDL_Thread *thread = work->thread;
    SDL_SetAtomicInt(&work->cancelled, 1);
    s_android_file = NULL;
    /* A provider's read cannot be interrupted: leave a running worker to free itself. */
    if (SDL_CompareAndSwapAtomicInt(&work->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_ABANDONED)) {
        SDL_DetachThread(thread);
        return;
    }
    SDL_WaitThread(thread, NULL);
    free(work);
}

static void player_take_android_file_pick(const PlayerUiNk *ui, PlayerApp *app) {
    const unsigned nav_serial = player_ui_nk_nav_serial(ui);
    char text[NK_MAX_PATH];
    unsigned serial = 0u;
    if (player_pick_waits(ui, app, PLAYER_PICK_ANDROID_FILE)) return;
    SDL_LockSpinlock(&s_android_file_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_android_file_reply, &serial, text,
                                                              sizeof(text));
    SDL_UnlockSpinlock(&s_android_file_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
    if (!player_app_pick_accept(app, PLAYER_PICK_ANDROID_FILE, serial, nav_serial)) return;
    if (state == PLAYER_PICK_REPLY_PICKED) {
        /* It asks first; android_file_start_after_add goes on. */
        player_app_android_file_picked(app, text);
    } else if (state == PLAYER_PICK_REPLY_FAILED) {
        fprintf(stderr, "[PLAYER] The file picker could not open: %s\n", text);
        player_app_set_error_with_details(
            app, "ANDROID_FILE_FAILED", NK_UI_STR(ANDROID_FILE_PICKER_TITLE),
            NK_UI_STR(ANDROID_FILE_PICKER_BODY), text, "Back",
            app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    } else if (state == PLAYER_PICK_REPLY_TOO_LONG) {
        player_app_set_error(
            app, "ANDROID_FILE_FAILED", NK_UI_STR(ANDROID_FILE_REFUSED_TITLE),
            NK_UI_STR(ANDROID_FILE_TOO_LONG_BODY), "Back",
            app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    }
}

/* A game's Enhanced page > Add a texture pack (.zip) (#4081): the file picker, then a worker that
   copies the picked file and checks the copy. The request's number is the dialog's userdata, as
   with Choose APK. */
static PlayerPickReply s_texpack_zip_reply;
static SDL_SpinLock s_texpack_zip_reply_lock;

static void SDLCALL on_texpack_zip_dialog_callback(void *userdata, const char *const *filelist,
                                                   int filter) {
    const unsigned serial = (unsigned)(uintptr_t)userdata;
    PlayerPickReplyState state = PLAYER_PICK_REPLY_PICKED;
    const char *text = NULL;
    (void)filter;
    if (!filelist) {
        state = PLAYER_PICK_REPLY_FAILED;
        text = SDL_GetError();
    } else if (!filelist[0]) {
        state = PLAYER_PICK_REPLY_CANCELLED;
    } else if (strlen(filelist[0]) >= sizeof(s_texpack_zip_reply.path)) {
        state = PLAYER_PICK_REPLY_TOO_LONG;
    } else {
        text = filelist[0];
    }
    SDL_LockSpinlock(&s_texpack_zip_reply_lock);
    const bool kept = player_pick_reply_put(&s_texpack_zip_reply, serial, state, text);
    SDL_UnlockSpinlock(&s_texpack_zip_reply_lock);
    if (!kept) {
        fprintf(stderr, "[PLAYER] PICK_DROPPED: a late texture pack picker reply was not used (a "
                        "newer request replaced it).\n");
    }
}

static unsigned player_begin_texpack_zip_pick(PlayerApp *app, const PlayerUiNk *ui) {
    unsigned serial = player_app_pick_begin(app, PLAYER_PICK_TEXPACK_ZIP,
                                            player_ui_nk_nav_serial(ui));
    SDL_LockSpinlock(&s_texpack_zip_reply_lock);
    const bool older = player_pick_reply_begin(&s_texpack_zip_reply, serial);
    SDL_UnlockSpinlock(&s_texpack_zip_reply_lock);
    if (older) player_app_pick_dropped(app, PLAYER_PICK_TEXPACK_ZIP, "a newer request replaced it");
    return serial;
}

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt state;      /* PlayerContentImportState, as the disc import's */
    SDL_AtomicInt cancelled;
    SDL_AtomicInt percent;
    bool ok;
    char source[NK_MAX_PATH];
    char disc_id[PLAYER_DISC_ID_KEY_LEN];
    char dir[NK_MAX_PATH];
    char copy[NK_MAX_PATH];
    PlayerStageInbox *inbox;  /* kept while `copy` is there */
    PlayerTexpackZipError error;
} PlayerTexpackZipWork;

/* Only the main thread owns the pointer; the worker owns the rest until it publishes DONE. */
static PlayerTexpackZipWork *s_texpack_zip;

/* `drop` deletes a finished copy that no game takes. */
static void texpack_zip_work_free(PlayerTexpackZipWork *work, bool drop) {
    if (drop && work->ok) (void)nk_remove_utf8(work->copy);
    player_stage_release_inbox(work->inbox);
    free(work);
}

static bool texpack_zip_work_cancelled(void *ctx) {
    return SDL_GetAtomicInt(&((PlayerTexpackZipWork *)ctx)->cancelled) != 0;
}

static void texpack_zip_work_progress(void *ctx, uint64_t copied, int64_t expected) {
    PlayerTexpackZipWork *work = (PlayerTexpackZipWork *)ctx;
    if (expected > 0) {
        SDL_SetAtomicInt(&work->percent, copied >= (uint64_t)expected
                                             ? 100 : (int)(copied * 100u / (uint64_t)expected));
    }
}

/* The copy, the same for Android's content:// document and a desktop's file path. */
static bool texpack_zip_copy(const char *source, const char *dest_dir,
                             const PlayerStageImportOptions *options, char *out_path,
                             size_t out_path_size, char *error, size_t error_size) {
    return player_host_import_content_uri(source, dest_dir, false, *options, out_path,
                                          out_path_size, NULL, NULL, 0u, error, error_size);
}

static int SDLCALL texpack_zip_worker(void *ctx) {
    PlayerTexpackZipWork *work = (PlayerTexpackZipWork *)ctx;
    PlayerTexpackZipJob job = {
        .source = work->source,
        .disc_id = work->disc_id,
        .dest_dir = work->dir,
        .copy = texpack_zip_copy,
        .cancelled = texpack_zip_work_cancelled,
        .progress = texpack_zip_work_progress,
        .ctx = work,
    };
    work->ok = player_texpack_zip_run(&job, work->copy, &work->inbox, &work->error);
    if (!SDL_CompareAndSwapAtomicInt(&work->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_DONE))
        texpack_zip_work_free(work, true);
    return 0;
}

/* The picked file, for the game the page asked for (app->texpack_zip.key). */
static void texpack_zip_start(PlayerApp *app, const char *source) {
    if (s_texpack_zip) return;
    PlayerTexpackZipWork *work = (PlayerTexpackZipWork *)calloc(1, sizeof(*work));
    if (work && strlen(source) < sizeof(work->source) &&
        player_texpack_zip_inbox(work->dir, sizeof(work->dir))) {
        memcpy(work->source, source, strlen(source) + 1u);
        memcpy(work->disc_id, app->texpack_zip.key, sizeof(work->disc_id));
        SDL_SetAtomicInt(&work->percent, -1);
        work->thread = SDL_CreateThread(texpack_zip_worker, "texpack-zip", work);
    }
    if (!work || !work->thread) {
        PlayerTexpackZipError error = {0};
        (void)snprintf(error.message, sizeof(error.message), "%s",
                       NK_UI_STR(TEXPACK_ZIP_UNREADABLE));
        (void)snprintf(error.details, sizeof(error.details), "The worker did not start.");
        free(work);
        (void)player_app_texpack_zip_end(app, NULL, &error);
        return;
    }
    s_texpack_zip = work;
    player_app_texpack_zip_begin(app);
}

static void texpack_zip_poll(PlayerApp *app) {
    PlayerTexpackZipWork *work = s_texpack_zip;
    if (!work) return;
    if (app->texpack_zip.cancel) SDL_SetAtomicInt(&work->cancelled, 1);
    if (SDL_GetAtomicInt(&work->state) != CONTENT_IMPORT_DONE) {
        player_app_texpack_zip_progress(app, SDL_GetAtomicInt(&work->percent));
        return;
    }
    const bool cancelled = SDL_GetAtomicInt(&work->cancelled) != 0;
    if (!cancelled && !player_app_texpack_zip_can_end(app, !work->ok)) return;
    SDL_WaitThread(work->thread, NULL);
    s_texpack_zip = NULL;
    const bool card_open = app->active_view == VIEW_ERROR;
    ErrorState open_card;
    if (card_open) open_card = app->last_error;
    if (cancelled) {
        (void)player_app_texpack_zip_end(app, NULL, NULL);
    } else if (player_app_texpack_zip_end(app, work->ok ? work->copy : NULL, &work->error)) {
        printf("[PLAYER] Texture pack added from a .zip.\n");
    }
    if (card_open) player_app_defer_background_result(app, &open_card);
    texpack_zip_work_free(work, cancelled);
}

static void texpack_zip_shutdown(void) {
    PlayerTexpackZipWork *work = s_texpack_zip;
    if (!work) return;
    SDL_Thread *thread = work->thread;
    SDL_SetAtomicInt(&work->cancelled, 1);
    s_texpack_zip = NULL;
    /* A provider's read cannot be interrupted: leave a running worker to free itself. What it
       leaves in the inbox goes at the next start. */
    if (SDL_CompareAndSwapAtomicInt(&work->state, CONTENT_IMPORT_RUNNING, CONTENT_IMPORT_ABANDONED)) {
        SDL_DetachThread(thread);
        return;
    }
    SDL_WaitThread(thread, NULL);
    texpack_zip_work_free(work, true);
}

static void player_take_texpack_zip_pick(const PlayerUiNk *ui, PlayerApp *app) {
    char text[NK_MAX_PATH];
    unsigned serial = 0u;
    if (player_pick_waits(ui, app, PLAYER_PICK_TEXPACK_ZIP)) return;
    SDL_LockSpinlock(&s_texpack_zip_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_texpack_zip_reply, &serial, text,
                                                              sizeof(text));
    SDL_UnlockSpinlock(&s_texpack_zip_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
    if (!player_app_pick_accept(app, PLAYER_PICK_TEXPACK_ZIP, serial, player_ui_nk_nav_serial(ui)))
        return;
    const PlayerView back = app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view;
    if (state == PLAYER_PICK_REPLY_PICKED) {
        texpack_zip_start(app, text);
    } else if (state == PLAYER_PICK_REPLY_FAILED) {
        fprintf(stderr, "[PLAYER] The file picker could not open: %s\n", text);
        player_app_set_error_with_details(app, "TEXTURE_PACK_PICKER_FAILED",
                                          NK_UI_STR(TEXPACK_ZIP_PICKER_TITLE),
                                          NK_UI_STR(TEXPACK_ZIP_PICKER_BODY), text, "Back", back);
    } else if (state == PLAYER_PICK_REPLY_TOO_LONG) {
        player_app_set_error(app, "TEXTURE_PACK_PICKER_FAILED",
                             NK_UI_STR(TEXPACK_ZIP_REFUSED_TITLE),
                             NK_UI_STR(TEXPACK_ZIP_TOO_LONG_BODY), "Back", back);
    }
}

/* Add was chosen for the picked file: only now is it copied and unpacked. */
static void android_file_start_after_add(PlayerApp *app) {
    char source[NK_MAX_PATH];
    if (player_app_android_file_take(app, source, sizeof(source))) {
        android_file_start(app, source);
    }
}

static void player_release_save_folder(const PlayerUiNk *ui) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    printf("[PLAYER_UI_TEST] save_folder released copying=%d\n", player_ui_nk_saves_job_runs(ui));
#else
    (void)ui;
#endif
    if (!s_save_request) return;
    (void)player_host_save_folder(s_save_request, PLAYER_SAVE_RELEASE, NULL, 0);
    s_save_request = 0;
    s_save_prepared = false;
}

static void player_poll_save_tree(PlayerUiNk *ui, PlayerApp *app) {
    PlayerSaveOperation operation = PLAYER_SAVE_POLL;
    if (s_save_prepared) return;
    if (!s_save_request) {
        app->request_save_folder_picker = false;
        s_save_request = ++s_save_sequence;
        operation = PLAYER_SAVE_OPEN;
    }
    PlayerSaveSelection result = player_host_save_folder(
        s_save_request, operation, app->saves_picked, sizeof(app->saves_picked));
    if (result == PLAYER_SAVE_PENDING) return;
    if (result == PLAYER_SAVE_PREPARED) {
        app->saves_pick_ready = true;
        s_save_prepared = true;
        return;
    }
    char check[32];
    (void)snprintf(check, sizeof(check), "%.31s",
                   result == PLAYER_SAVE_UNREADABLE ? app->saves_picked : "");
    player_release_save_folder(ui);
    player_ui_nk_cancel_save_pick(ui, app);
    if (result == PLAYER_SAVE_UNAVAILABLE) {
        player_app_set_error(app, "SAVES_PICKER_FAILED", "The folder picker didn't open",
                             "Android couldn't open the folder picker. Choose Back and try "
                             "Add a save again. No save was added.", "Back", app->active_view);
    } else if (result == PLAYER_SAVE_UNREADABLE) {
        player_app_save_copy_failed(app, check);
    }
}

/* Copy to a folder (#4495): one step of the host's copy, which ends when its card goes away. */
static void player_poll_save_copy(PlayerUiNk *ui, PlayerApp *app, bool running) {
    PlayerSaveCopy *copy = &app->save_copy;
    PlayerSaveCopyResult result;
    char text[NK_MAX_PATH + 200];
    player_ui_nk_update_save_copy(ui, app, running);
    if (copy->state == PLAYER_SAVE_COPY_IDLE || copy->state == PLAYER_SAVE_COPY_PREPARING) return;
    const bool held = running && player_ui_nk_holds_save_copy(ui, app);
    const PlayerSaveOperation operation =
        !held || copy->state == PLAYER_SAVE_COPY_STOPPING ? PLAYER_SAVE_RELEASE
        : copy->state == PLAYER_SAVE_COPY_ASKED           ? PLAYER_SAVE_OPEN
                                                          : PLAYER_SAVE_POLL;
    if (!player_host_save_copy(operation, copy, &result)) {
        copy->state = PLAYER_SAVE_COPY_RUNNING;
        return;
    }
    (void)nk_remove_utf8(copy->zip);
    copy->state = PLAYER_SAVE_COPY_IDLE;
    const bool done = player_app_save_copy_text(&result, text, sizeof(text));
    if (text[0]) printf("[PLAYER] SAVE_COPY: %s\n", text);
    if (held) player_ui_nk_save_copy_over(ui, text, done);
}

static void player_take_save_folder_pick(PlayerUiNk *ui, PlayerApp *app) {
    char text[NK_MAX_PATH];
    unsigned serial = 0u;
    if (player_app_removal_running(app) || player_ui_nk_save_pick_waits(ui, app)) return;
    SDL_LockSpinlock(&s_save_reply_lock);
    const PlayerPickReplyState state = player_pick_reply_take(&s_save_reply, &serial, text,
                                                              sizeof(text));
    SDL_UnlockSpinlock(&s_save_reply_lock);
    if (state == PLAYER_PICK_REPLY_NONE) return;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* #4651: change only the owner, before either of the two ownership checks. */
    const char *other = app->game_count > 1 ? getenv("NK_UI_TEST_SAVE_PICK_OTHER_GAME") : NULL;
    if (other && strcmp(other, "take") == 0) app->saves_pick_game = player_game_identity(&app->games[1]);
#endif
    /* A reply that is not used still ends the page's wait for it: under the developer log (F12)
       the page is still there, and would take no other press than Back. */
    const bool used = player_app_pick_accept(app, PLAYER_PICK_SAVE, serial,
                                             player_ui_nk_nav_serial(ui)) &&
                      player_ui_nk_holds_save_pick(ui, app);
    if (!used || state != PLAYER_PICK_REPLY_PICKED) player_ui_nk_cancel_save_pick(ui, app);
    if (!used) return;
    if (state == PLAYER_PICK_REPLY_PICKED) {
        (void)snprintf(app->saves_picked, sizeof(app->saves_picked), "%s", text);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (other && strcmp(other, "use") == 0) app->saves_pick_game = player_game_identity(&app->games[1]);
        player_ui_test_report_pick_taken("save");
#endif
        app->saves_pick_ready = true;
    } else if (state == PLAYER_PICK_REPLY_FAILED) {
        fprintf(stderr, "[PLAYER] The folder picker could not open: %s\n", text);
        player_app_set_error_with_details(
            app, "SAVES_PICKER_FAILED", "The folder picker didn't open",
            nk_platform_host_kind() == NK_HOST_ANDROID
                ? "No save was added. Choose Back to return to your saves. If you report "
                  "this, use Copy details to include the picker error."
                : "Nakagawa couldn't show a folder picker, so no save was added. Copy the save's "
                  "folder into PSP/SAVEDATA in the save folder yourself. Open save folder shows where.",
            text, "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    } else if (state == PLAYER_PICK_REPLY_TOO_LONG) {
        player_app_set_error(
            app, "SAVES_ADD_FAILED", "Save not added",
            "The folder is too deep for Nakagawa to read, so no save was added. Copy it to a "
            "shorter path, such as your Desktop, and add it from "
            "there.",
            "Back", app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
    }
}

#define PLAYER_WINDOW_MIN_LOGICAL_WIDTH 960
#define PLAYER_WINDOW_MIN_LOGICAL_HEIGHT 540

static SDL_DisplayID player_window_display(const PlayerSettings *settings) {
    SDL_DisplayID display = 0;
    if (settings && settings->launcher_window_position_valid) {
        SDL_Point center = {
            settings->launcher_window_x + settings->launcher_window_width / 2,
            settings->launcher_window_y + settings->launcher_window_height / 2
        };
        display = SDL_GetDisplayForPoint(&center);
    }
    if (!display) display = SDL_GetPrimaryDisplay();
    return display;
}

static bool player_display_usable_bounds(SDL_DisplayID display, SDL_Rect *bounds) {
    if (!display || !bounds) return false;
    if (!SDL_GetDisplayUsableBounds(display, bounds)) {
        if (!SDL_GetDisplayBounds(display, bounds)) return false;
    }
    return bounds->w > 0 && bounds->h > 0;
}

static float player_display_content_scale(SDL_DisplayID display) {
    float scale = SDL_GetDisplayContentScale(display);
    if (scale < 1.0f || scale > 3.0f) scale = 1.0f;
    return scale;
}

/* Records the desktop bounds of the display that holds the launcher window, read
 * just before a launch so the game window opens on that display (the runtime gets
 * them as SR_LAUNCHER_DISPLAY_BOUNDS). The child cannot use our SDL_DisplayID: IDs
 * are per process. Unknown bounds are left zero and the game uses the primary. */
static void player_note_launcher_display(PlayerApp *app, SDL_Window *window) {
    if (!app) return;
    memset(app->launcher_display_bounds, 0, sizeof(app->launcher_display_bounds));
    SDL_DisplayID display = window ? SDL_GetDisplayForWindow(window) : 0;
    SDL_Rect bounds;
    if (!display || !SDL_GetDisplayBounds(display, &bounds) || bounds.w <= 0 ||
        bounds.h <= 0) {
        fprintf(stderr, "[PLAYER] Launcher display unknown (%s); the game opens on the "
                        "primary display.\n", SDL_GetError());
        return;
    }
    app->launcher_display_bounds[0] = bounds.x;
    app->launcher_display_bounds[1] = bounds.y;
    app->launcher_display_bounds[2] = bounds.w;
    app->launcher_display_bounds[3] = bounds.h;
}

static PlayerWindowFrame player_estimated_window_frame(float content_scale) {
    PlayerWindowFrame frame;
    frame.left = (int)(8.0f * content_scale + 0.999f);
    frame.right = frame.left;
    frame.top = (int)(32.0f * content_scale + 0.999f);
    frame.bottom = frame.left;
    return frame;
}

static PlayerWindowRect player_requested_window(const PlayerSettings *settings,
                                                 float content_scale) {
    PlayerWindowRect requested;
    requested.x = settings ? settings->launcher_window_x : 0;
    requested.y = settings ? settings->launcher_window_y : 0;
    if (settings && settings->launcher_window_position_valid) {
        requested.width = settings->launcher_window_width;
        requested.height = settings->launcher_window_height;
    } else {
        requested.width = (int)(PLAYER_UI_DESIGN_WIDTH * content_scale + 0.5f);
        requested.height = (int)(PLAYER_UI_DESIGN_HEIGHT * content_scale + 0.5f);
    }
    return requested;
}

static bool player_apply_window_geometry(SDL_Window *window,
                                         PlayerWindowRect requested,
                                         PlayerWindowRect usable,
                                         PlayerWindowFrame frame,
                                         bool position_valid,
                                         PlayerWindowRect *fitted) {
    PlayerWindowRect next;
    if (!window || !player_window_fit_to_display(requested, usable, frame,
                                                 position_valid, &next)) {
        return false;
    }
    bool size_set = SDL_SetWindowSize(window, next.width, next.height);
    bool position_set = SDL_SetWindowPosition(window, next.x, next.y);
    if (fitted) *fitted = next;
    return size_set && position_set;
}

static bool player_refit_to_actual_frame(SDL_Window *window,
                                         PlayerWindowRect requested,
                                         SDL_Rect usable,
                                         bool position_valid,
                                         PlayerWindowRect *fitted) {
    int top = 0;
    int left = 0;
    int bottom = 0;
    int right = 0;
    if (!SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right)) {
        return false;
    }
    PlayerWindowRect usable_rect = { usable.x, usable.y, usable.w, usable.h };
    PlayerWindowFrame frame = { top, left, bottom, right };
    return player_apply_window_geometry(window, requested, usable_rect, frame,
                                        position_valid, fitted);
}

static void player_capture_window_settings(PlayerApp *app, SDL_Window *window) {
    if (!app || !window) return;
    Uint32 flags = SDL_GetWindowFlags(window);
    if (nk_platform_host_kind() == NK_HOST_ANDROID) return;
    app->settings.launcher_fullscreen = (flags & SDL_WINDOW_FULLSCREEN) != 0;
    if (app->settings.launcher_fullscreen) return;

    app->settings.launcher_window_maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    if (flags & SDL_WINDOW_MINIMIZED) return;
    if (app->settings.launcher_window_maximized) return;

    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    if (SDL_GetWindowPosition(window, &x, &y) &&
        SDL_GetWindowSize(window, &width, &height) &&
        width >= 320 && height >= 240) {
        app->settings.launcher_window_x = x;
        app->settings.launcher_window_y = y;
        app->settings.launcher_window_width = width;
        app->settings.launcher_window_height = height;
        app->settings.launcher_window_position_valid = true;
    }
}

static void player_apply_launcher_fullscreen(PlayerApp *app, SDL_Window *window,
                                              bool *applied_fullscreen) {
    if (!app || !window || !applied_fullscreen) return;
    bool requested = app->settings.launcher_fullscreen;
    if (nk_platform_host_kind() == NK_HOST_ANDROID) {
        int w, h;
        float scale = SDL_GetWindowDisplayScale(window);
        if (!(scale > 0)) scale = 1;
        if (!SDL_GetWindowSizeInPixels(window, &w, &h)) return;
        requested = w > h && (requested || player_ui_compact(nk_platform_device_form(), w / scale, h / scale));
    }
    if (requested == *applied_fullscreen) return;
    if (SDL_SetWindowFullscreen(window, requested)) {
        *applied_fullscreen = requested;
    } else {
        app->settings.launcher_fullscreen = *applied_fullscreen;
        snprintf(app->settings_notice, sizeof(app->settings_notice),
                 "Could not change launcher fullscreen mode: %.72s",
                 SDL_GetError());
        (void)player_app_persist_settings(app);
    }
}

/* Brings the launcher's window to the front at the size it has. Only a minimized one is
   restored: SDL_RestoreWindow also takes a maximized window back to its small size (#5916). */
static void player_window_to_front(SDL_Window *window) {
    const bool minimized =
        (player_ui_test_front_flags(SDL_GetWindowFlags(window)) & SDL_WINDOW_MINIMIZED) != 0;
    player_ui_test_report_window_front(minimized);
    if (minimized) (void)SDL_RestoreWindow(window);
    (void)SDL_RaiseWindow(window);
}

static bool player_confirm_quit(SDL_Window *window, PlayerApp *app) {
    if (player_app_take_close_confirmation_fallback(app)) {
        fprintf(stderr,
                "[PLAYER] Close confirmation was unavailable; the second close request is treated as explicit force-quit.\n");
        return player_app_close_decision(app, true) == PLAYER_CLOSE_QUIT;
    }
    if (player_app_close_decision(app, false) != PLAYER_CLOSE_CONFIRM_REQUIRED) {
        return true;
    }

    /* Short labels: SDL3's Windows box does not widen a button for a long one
       (PLAYER_DIALOG_BUTTON_LABEL_MAX). Cancel stays the Return and Escape
       default. */
    const SDL_MessageBoxButtonData buttons[] = {
        { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT |
              SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,
          0, PLAYER_QUIT_DIALOG_CANCEL_LABEL },
        { 0, 1, PLAYER_QUIT_DIALOG_QUIT_LABEL }
    };
    char message[NK_MAX_TITLE_LEN + 128];
    player_app_quit_confirmation_message(app, message, sizeof(message));
    const SDL_MessageBoxData dialog = {
        SDL_MESSAGEBOX_WARNING,
        window,
        PLAYER_QUIT_DIALOG_TITLE,
        message,
        (int)(sizeof(buttons) / sizeof(buttons[0])),
        buttons,
        NULL
    };
    int button_id = 0;
    bool dialog_shown = false;
    /* The box is owned by the launcher window: bring that to the front first,
       or the box opens behind the running game's window. No box opens under
       SR_WINDOW_HIDDEN, so nothing is brought forward then. */
    if (window != NULL && !player_host_dialogs_hidden()) player_window_to_front(window);
    player_ui_test_report_quit_dialog(&dialog);
    if (!player_ui_test_messagebox_fails()) {
        dialog_shown = player_host_show_message_box(&dialog, &button_id);
    }
    if (!dialog_shown) {
        player_app_note_close_confirmation_failure(app);
        fprintf(stderr,
                "[PLAYER] Close confirmation failed: %.160s. Repeat the close request to force-quit safely.\n",
                SDL_GetError());
        return false;
    }
    return player_app_close_decision(app, button_id == 1) == PLAYER_CLOSE_QUIT;
}

/* Keep the user-input mapping in one place so the native loop and the headless
 * regression drive the same SDL event path. Worker and device-lifecycle events
 * remain owned by the loop because they carry live handles. */
/* Select is held: with R it toggles the developer log panel. */
static bool s_pad_select_held;

/* When the page after a removal was first drawn: a press made before it was meant for the
   card that is gone (#5531). */
static uint64_t s_press_from_ns;

/* What the player has seen. A confirm acts only on that: one made before the frame that shows
   what the last confirm or Back did, or before a page's first frame, does nothing (#6276). */
static struct {
    uint64_t page;        /* player_ui_nk_page_key of the page the last frame drew */
    uint64_t page_ns;     /* that page's first frame */
    uint64_t confirm_ns;  /* the frame after the last confirm or Back */
    bool undrawn;         /* a confirm, a Back or a refused frame's move no frame has shown yet */
} s_seen;

/* Whether the event is a press, by a key, a button, a stick, the pointer or typed text. A
   release is none: what was held when the removal began is let go of as usual. */
static bool player_event_is_press(const SDL_Event *event) {
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_PEN_DOWN:
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        /* A stick or trigger pushed; its way back to rest passes. */
        return event->gaxis.value > 8192 || event->gaxis.value < -8192;
    default:
        return false;
    }
}

/* Whether the event confirms: Enter, a controller's confirm button, a click or a tap. */
static bool player_event_confirms(const PlayerApp *app, const PlayerUiNk *next_ui, const SDL_Event *event) {
    int face;
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
        return !event->key.repeat && (event->key.key == SDLK_RETURN || event->key.key == SDLK_KP_ENTER) &&
               (event->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) == 0;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        return event->button.button == SDL_BUTTON_LEFT;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        face = player_ui_nk_pad_face(next_ui, event);
        /* Setup asks which of the two confirms: there both do. */
        return face == SDL_GAMEPAD_BUTTON_SOUTH ||
               (face == SDL_GAMEPAD_BUTTON_EAST && app->active_view == VIEW_SETUP_WIZARD &&
                app->wizard.step == WIZARD_STEP_CONTROLS);
    default:
        return false;
    }
}

/* Whether the event goes back: Esc, Backspace, the system's Back, a mouse's back button or a
   controller's. */
static bool player_event_goes_back(const PlayerUiNk *next_ui, const SDL_Event *event) {
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
        return event->key.key == SDLK_ESCAPE || event->key.key == SDLK_BACKSPACE ||
               event->key.key == SDLK_AC_BACK;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        return event->button.button == SDL_BUTTON_X1;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        return player_ui_nk_pad_face(next_ui, event) == SDL_GAMEPAD_BUTTON_EAST;
    default:
        return false;
    }
}

/* Whether a frame has shown the page as it is now. The keys of an open text box stay where they
   are, so quick typing on them waits for none. */
static bool player_page_seen(const PlayerApp *app, const PlayerUiNk *next_ui) {
    return player_ui_nk_page_key(next_ui, app) == s_seen.page &&
           (!s_seen.undrawn || player_ui_nk_find_open(next_ui) || player_ui_nk_nickname_open(next_ui));
}

/* Whether a confirm was made on something the player had not seen (s_seen). */
static bool player_confirm_is_early(const PlayerApp *app, const PlayerUiNk *next_ui, const SDL_Event *event) {
    if (!player_page_seen(app, next_ui) || event->common.timestamp < s_seen.page_ns) return true;
    return event->common.timestamp < s_seen.confirm_ns && !player_ui_nk_find_open(next_ui) &&
           !player_ui_nk_nickname_open(next_ui);
}

/* Presses made while a game is removed do nothing, then or on the next page, and neither does a
   confirm made too early. */
static bool player_press_is_dropped(const PlayerApp *app, const PlayerUiNk *next_ui, const SDL_Event *event) {
    if (!player_event_is_press(event)) return false;
    if (player_app_removal_running(app) || event->common.timestamp < s_press_from_ns) return true;
    if (player_event_confirms(app, next_ui, event)) {
        if (player_confirm_is_early(app, next_ui, event)) return true;
        s_seen.undrawn = true;
    } else if (player_event_goes_back(next_ui, event)) {
        s_seen.undrawn = true;
    }
    return false;
}

/* Before a frame: whether a press acts in it. What that does is shown by the next one. */
static bool player_frame_acts(const PlayerUiNk *next_ui) {
    const bool acts = player_ui_nk_press_waits(next_ui);
    if (acts) s_seen.undrawn = true;
    return acts;
}

/* After it: a page the frame itself opened is also shown by the next one. A frame that could not
   be shown may have moved the focus, so nothing is confirmed until one is. */
static void player_note_seen(const PlayerApp *app, const PlayerUiNk *next_ui, bool acts) {
    uint64_t shown_ns = 0u;
    const uint64_t page = player_ui_nk_drawn_page(next_ui, &shown_ns);
    if (page == 0u) {
        s_seen.undrawn = true;
        return;
    }
    if (page != s_seen.page) {
        s_seen.page = page;
        s_seen.page_ns = shown_ns;
    }
    if (s_seen.undrawn && !acts && page == player_ui_nk_page_key(next_ui, app)) {
        s_seen.undrawn = false;
        s_seen.confirm_ns = shown_ns;
    }
}

/* B on the Controls page's buttons: a short press is only shown there, a held one goes back. */
static NkPadHold s_pad_back_hold;

/* The Controls page itself, not a calibration step, the mouse aiming settings, the second stick's
   buttons or a control waiting to be bound: there B has its own meaning. */
static bool player_controls_buttons_shown(const PlayerApp *app) {
    return app->active_view == VIEW_CONTROLLER_SETTINGS &&
           !input_settings_is_capturing(&app->input_settings) &&
           !input_settings_is_calibrating(&app->input_settings) &&
           !input_settings_aim_is_open(&app->input_settings) &&
           !app->input_settings.touch_open &&
           !input_settings_second_stick_is_open(&app->input_settings) &&
           !input_settings_pad_setup_active(&app->input_settings);
}

/* Back, from Escape or the controller's East button: one ladder of views, so a
   view added later goes back the same way from both. Only Escape cancels a
   control's capture (a controller press during it is the binding) and asks to
   quit at the library, where the next UI asks instead (PLAYER_UI_ROUTE_LEAVE). */
static void player_go_back(PlayerApp *app, SDL_Window *window, bool *running,
                           bool from_keyboard) {
    if (app->collection.phase != PLAYER_COLLECTION_CLOSED) {
        player_collection_close(app);
    } else if (player_app_asking_remove_fonts(app)) {
        player_app_answer_remove_fonts(app, false);
    } else if (app->active_view == VIEW_UPDATES && app->update.charge_question) {
        app->update.charge_question = false;   /* Back answers the question with Cancel */
    } else if (app->active_view == VIEW_SETUP_WIZARD) {
        player_app_wizard_back(app);
    } else if (app->active_view == VIEW_CONTROLLER_SETTINGS) {
        if (from_keyboard && input_settings_is_capturing(&app->input_settings)) {
            input_settings_cancel_capture(&app->input_settings);
        } else if (input_settings_pad_setup_active(&app->input_settings)) {
            input_settings_pad_setup_cancel(&app->input_settings);
        } else if (input_settings_is_calibrating(&app->input_settings)) {
            input_settings_cancel_calibration(&app->input_settings);
        } else if (app->input_settings.touch_open) {
            app->input_settings.touch_open = false;
        } else if (input_settings_second_stick_is_open(&app->input_settings)) {
            input_settings_close_second_stick(&app->input_settings);
        } else if (input_settings_aim_is_open(&app->input_settings)) {
            /* The mouse aiming settings (#1791) go back to the keys they opened from. */
            input_settings_close_aim(&app->input_settings);
        } else if (player_leave_controls(app)) {
            player_app_set_view(app, VIEW_SETTINGS);
        }
    } else if (app->active_view == VIEW_PREREQ_CONSENT ||
               app->active_view == VIEW_PREREQ_PROGRESS ||
               app->active_view == VIEW_BUILDING_PACKAGE) {
        player_app_back_from_build(app);
    } else if (app->active_view == VIEW_CONFIRM_REMOVE_TOOLS) {
        player_app_set_view(app, VIEW_BUILD_CACHE);
    } else if (app->active_view == VIEW_CONFIRM_FACTORY_RESET) {
        /* From the second question, back to the choice. */
        player_app_set_view(app, app->factory_delete_asked ? VIEW_CONFIRM_FACTORY_RESET
                                                           : VIEW_SETTINGS);
    } else if (app->active_view == VIEW_CHEAT_DB || app->active_view == VIEW_CHEAT_DB_BUSY ||
               app->active_view == VIEW_CHEAT_DB_CONFIRM) {
        player_cheat_db_close(app);
    } else if (app->active_view == VIEW_ONLINE_PLAY_SETTINGS ||
               app->active_view == VIEW_ONLINE_CHECK) {
        player_app_set_view(app, VIEW_ONLINE_SETTINGS);
    } else if (app->active_view == VIEW_ONLINE_PLAY_CARD) {
        player_app_online_play_card_back(app);
    } else if (app->active_view == VIEW_ONLINE_PLAY_SERVERS) {
        player_app_online_play_leave_servers(app);
    } else if (app->steam_art_settings_open) {
        player_app_show_steam_art_settings(app, false);
    } else if (app->active_view == VIEW_ACHIEVEMENTS_CARD) {
        player_app_achievements_card_not_now(app);
    } else if (app->active_view == VIEW_ACHIEVEMENTS_SIGN_IN) {
        player_app_close_achievements_sign_in(app);
    } else if (app->active_view == VIEW_ONLINE_SETTINGS && app->achievements_sign_out_asked) {
        player_app_close_achievements_sign_out(app);
    } else if (app->active_view == VIEW_PREREQ_ABOUT) {
        player_app_close_notices(app);
    } else if ((app->active_view == VIEW_SETTINGS && (app->performance_page || app->move.open)) ||
               app->active_view == VIEW_BUILD_CACHE ||
               app->active_view == VIEW_UPDATES ||
               app->active_view == VIEW_ONLINE_SETTINGS ||
               app->active_view == VIEW_ACCESSIBILITY_SETTINGS ||
               app->active_view == VIEW_PROBLEM_REPORT) {
        player_app_set_view(app, VIEW_SETTINGS);
    } else if (app->active_view == VIEW_PSP_FONTS) {
        player_app_close_fonts_page(app);
    } else if (app->active_view == VIEW_ACE_SETTINGS) {
        player_app_close_enhanced_page(app);
    } else if (app->active_view == VIEW_DEVELOPER_LOG) {
        player_app_close_developer_log(app);
    } else if (app->active_view == VIEW_ERROR) {
        player_app_error_back(app);
    } else if (!player_view_is_library(app->active_view)) {
        player_app_set_view(app, VIEW_LIBRARY);
    } else if (from_keyboard) {
        if (player_confirm_quit(window, app)) *running = false;
    }
}

/* Backspace, the system's Back and the mouse's back button (X1) are Back: each is taken as Esc,
   so every view goes back the same way. A key the Controls page is waiting
   for keeps its own name, so Backspace can still be mapped, and so does
   Backspace in the library's find box and the nickname editor, where it
   deletes. */
static const SDL_Event *player_back_as_escape(const PlayerApp *app, const PlayerUiNk *next_ui,
                                              const SDL_Event *event, SDL_Event *escape) {
    bool backspace = (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) &&
                     event->key.key == SDLK_BACKSPACE && !player_ui_nk_find_open(next_ui) &&
                     !player_ui_nk_nickname_open(next_ui) &&
                     !(app->active_view == VIEW_CONTROLLER_SETTINGS &&
                       app->input_settings.device == INPUT_DEVICE_KEYBOARD &&
                       input_settings_is_capturing(&app->input_settings));
    bool x1 = (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
               event->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
              event->button.button == SDL_BUTTON_X1;
    /* The system's Back (Android's back button or gesture) keeps its scancode, so the
       launcher's input still tells it from a key and leaves the active input as it is. */
    bool system_back = (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) &&
                       event->key.key == SDLK_AC_BACK;
    bool key = backspace || system_back;
    if (!key && !x1) return event;
    memset(escape, 0, sizeof(*escape));
    escape->type = key ? event->type
        : event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    escape->key.windowID = key ? event->key.windowID : event->button.windowID;
    escape->key.key = SDLK_ESCAPE;
    escape->key.scancode = system_back ? SDL_SCANCODE_AC_BACK : SDL_SCANCODE_ESCAPE;
    escape->key.down = escape->type == SDL_EVENT_KEY_DOWN;
    escape->key.repeat = key && event->key.repeat;
    return escape;
}

/* Whether a pad button event is of the button that goes back: East, or South with confirm on the
   east button (#2576). */
static bool player_pad_goes_back(const PlayerUiNk *next_ui, const SDL_Event *event) {
    return player_ui_nk_pad_face(next_ui, event) == SDL_GAMEPAD_BUTTON_EAST;
}

static bool player_dispatch_ui_event(PlayerApp *app, PlayerUiNk *next_ui,
                                     SDL_Window *window, bool *running,
                                     bool *close_request_handled_in_batch,
                                     const SDL_Event *event) {
    SDL_Event escape;
    bool use_next_ui = player_ui_nk_view_active(next_ui, app);
    if (!app || !running || !event) return false;
    if (player_press_is_dropped(app, next_ui, event)) return true;
    /* SDL reports touch and pen presses as mouse presses too. Take only the mouse event. */
    if (use_next_ui && (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                        event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) &&
        player_ui_skip_start(player_ui_opening(next_ui))) return true;
    event = player_back_as_escape(app, next_ui, event, &escape);
    /* The build queue opened over a setup page hears keys and buttons before that page does. */
    if (use_next_ui && player_ui_nk_queue_open(next_ui) &&
        (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN))
        return player_ui_nk_handle_event(next_ui, event);
    if (app->active_view == VIEW_SETUP_WIZARD && app->wizard.step == WIZARD_STEP_CONTROLS &&
        event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && player_ui_nk_confirm_choice_focused(next_ui) &&
        (event->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH || event->gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) {
        if (app->settings.confirm_east != (event->gbutton.button == SDL_GAMEPAD_BUTTON_EAST))
            player_app_toggle_confirm_button(app);
        player_app_wizard_next(app);
        return true;
    }
    if (use_next_ui && player_ui_opening(next_ui)->page == PLAYER_OPEN_WELCOME &&
        (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN))
        return player_ui_nk_handle_event(next_ui, event);
    /* Every key and pad press ends touch input, the ones answered below before the UI sees
       them included, so the focus ring shows again (#4629). Keys typed into the find box or
       the nickname editor stay theirs. */
    if (use_next_ui && !player_ui_nk_find_open(next_ui) && !player_ui_nk_nickname_open(next_ui)) {
        player_ui_nk_note_host_press(next_ui, event);
    }
    /* The classic cheat code sees each press first, so its B and A are not also a Back, a
       Quit or a Select (launcher_secret.h); a control waiting for its binding keeps them. */
    if (use_next_ui && !(app->active_view == VIEW_CONTROLLER_SETTINGS &&
                         input_settings_is_capturing(&app->input_settings)) &&
        player_ui_nk_take_secret(next_ui, event)) {
        return true;
    }

    switch (event->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        /* SDL's quit alone (the system is ending the session) has no one to read the Controls
           page, so only a window that is closed waits for it. */
        if (player_app_close_request_batch_claim(
                close_request_handled_in_batch) &&
            player_confirm_quit(window, app) &&
            (event->type == SDL_EVENT_QUIT || player_leave_controls(app))) {
            /* Closing the window on the question about newer versions is No (#5840). */
            if (player_ui_nk_update_question_open(next_ui)) {
                player_app_update_question_answer(app, false);
            }
            *running = false;
        }
        return true;
    case SDL_EVENT_WINDOW_RESIZED:
        app->window_width = event->window.data1;
        app->window_height = event->window.data2;
        if (!(SDL_GetWindowFlags(window) &
              (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED |
               SDL_WINDOW_MINIMIZED))) {
            app->settings.launcher_window_width = event->window.data1;
            app->settings.launcher_window_height = event->window.data2;
        }
        return true;
    case SDL_EVENT_WINDOW_MOVED:
        if (!(SDL_GetWindowFlags(window) &
              (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED |
               SDL_WINDOW_MINIMIZED))) {
            app->settings.launcher_window_x = event->window.data1;
            app->settings.launcher_window_y = event->window.data2;
            app->settings.launcher_window_position_valid = true;
        }
        return true;
    case SDL_EVENT_WINDOW_MAXIMIZED:
        app->settings.launcher_window_maximized = true;
        return true;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        /* B held on the Controls page does not go back while another window has the pad. */
        if (event->type == SDL_EVENT_WINDOW_FOCUS_LOST) s_pad_back_hold.down = false;
        /* The launcher music pauses while the window is away (#2207). */
        player_ui_nk_note_window_focus(next_ui, event->type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        return true;
    case SDL_EVENT_WINDOW_RESTORED:
        app->settings.launcher_window_maximized =
            (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
        return true;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        /* The pointer is the launcher's; its hover ends with the pointer off
           the window. */
        return use_next_ui && player_ui_nk_handle_event(next_ui, event);
    case SDL_EVENT_KEY_DOWN:
        /* Back is once for each press: a held Esc (or Backspace, or the system's Back) asks
           nothing again and does not go on through the pages behind (#5916). */
        if (event->key.repeat && event->key.key == SDLK_ESCAPE) return true;
        if (app->active_view == VIEW_CONTROLLER_SETTINGS &&
            app->input_settings.device == INPUT_DEVICE_KEYBOARD &&
            input_settings_is_capturing(&app->input_settings) &&
            event->key.key != SDLK_ESCAPE) {
            /* While a PSP button waits for a key, the next key pressed is its
               key, by position (the scancode). Esc still stops the wait below. */
            if (!event->key.repeat) {
                (void)input_settings_feed_capture_key(&app->input_settings,
                                                      (int)event->key.scancode);
            }
            return true;
        }
        if (!event->key.repeat && event->key.key == SDLK_F12 &&
            app->settings.developer_mode && !player_nickname_question_open(app, next_ui)) {
            /* The developer log panel, from any launcher view. */
            if (app->active_view == VIEW_DEVELOPER_LOG) {
                player_app_close_developer_log(app);
            } else {
                (void)player_app_open_developer_log(app);
            }
            return true;
        }
        if (!event->key.repeat &&
            (event->key.key == SDLK_F11 ||
             ((event->key.key == SDLK_RETURN || event->key.key == SDLK_KP_ENTER) &&
              (event->key.mod & SDL_KMOD_ALT)))) {
            player_app_toggle_launcher_fullscreen(app);
        } else if (use_next_ui && (player_ui_nk_find_open(next_ui) ||
                                   player_ui_nk_nickname_open(next_ui))) {
            /* The library's find box and the nickname editor take the keyboard:
               letters are typed, and Esc closes them instead of asking to quit. */
            return player_ui_nk_handle_event(next_ui, event);
        } else if (use_next_ui && !event->key.repeat && event->key.key == SDLK_O &&
                   !app->wizard.is_extracting && player_view_is_library(app->active_view) &&
                   player_ui_nk_at_library_root(next_ui)) {
            /* The library's shortcuts work the same in the next UI: O adds a
               disc image, S opens Settings. */
            app->request_file_picker = true;
        } else if (use_next_ui && !event->key.repeat && event->key.key == SDLK_S &&
                   player_view_is_library(app->active_view)) {
            player_app_set_view(app, VIEW_SETTINGS);
        } else if (use_next_ui && !(event->key.key == SDLK_ESCAPE &&
                                    !player_view_is_library(app->active_view))) {
            return player_ui_nk_handle_event(next_ui, event);
        } else if (event->key.key == SDLK_ESCAPE) {
            if (!use_next_ui || app->active_view != VIEW_SETTINGS || !player_ui_nk_settings_back(next_ui))
                player_go_back(app, window, running, true);
        }
        return true;
    case SDL_EVENT_KEY_UP:
        if (use_next_ui) return player_ui_nk_handle_event(next_ui, event);
        return false;
    case SDL_EVENT_TEXT_INPUT:
        /* Typed text, while the library's find box has SDL's text input on. */
        if (use_next_ui) return player_ui_nk_handle_event(next_ui, event);
        return false;
    case SDL_EVENT_MOUSE_WHEEL:
        return use_next_ui && player_ui_nk_handle_event(next_ui, event);
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        /* A trigger is the binding of a control waiting to be bound. */
        if (app->active_view == VIEW_CONTROLLER_SETTINGS &&
            input_settings_is_capturing(&app->input_settings) &&
            (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
             event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
            event->gaxis.value > 16000) {
            NkBindingSource src = {NK_BINDING_NONE, 0, 0};
            src.type = NK_BINDING_HOST_TRIGGER;
            src.index = event->gaxis.axis;
            input_settings_feed_capture_source(&app->input_settings, src);
        }
        /* The sticks are no binding, and move nothing while the page reads them
           (player_ui_nk_hold_sticks). The UI always hears them and the triggers, or one let go
           during the wait would stay held for it. */
        return !use_next_ui || player_ui_nk_handle_event(next_ui, event);
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (event->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) {
            s_pad_select_held = true;
        } else if (event->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER &&
                   s_pad_select_held && app->settings.developer_mode &&
                   app->active_view != VIEW_CONTROLLER_SETTINGS &&
                   !player_nickname_question_open(app, next_ui)) {
            /* Select + R: the developer log panel, except where buttons are tried. */
            if (app->active_view == VIEW_DEVELOPER_LOG) {
                player_app_close_developer_log(app);
            } else {
                (void)player_app_open_developer_log(app);
            }
            return true;
        }
        if (use_next_ui && player_ui_nk_nickname_open(next_ui)) {
            /* The nickname editor (#2197) takes every press while it is open: its
               keyboard's keys and shortcuts, B (Cancel) and Start (Done) too, which
               the routes below would give to the page under it. */
            return player_ui_nk_handle_event(next_ui, event);
        }
        /* Start opens Settings from the library, except while the find box is
           open: its keyboard takes Start as Done (#2206). */
        if (use_next_ui && event->gbutton.button == SDL_GAMEPAD_BUTTON_START &&
            player_view_is_library(app->active_view) && !player_ui_nk_find_open(next_ui)) {
            player_app_set_view(app, VIEW_SETTINGS);
            return true;
        }
        /* While a control waits to be bound, the next press is its binding. */
        if (app->active_view == VIEW_CONTROLLER_SETTINGS &&
            input_settings_is_capturing(&app->input_settings)) {
            NkBindingSource src = {NK_BINDING_NONE, 0, 0};
            if (app->input_settings.device == INPUT_DEVICE_KEYBOARD) {
                /* A controller has no keys: its press stops the wait for one. */
                input_settings_cancel_capture(&app->input_settings);
                return true;
            }
            src.type = NK_BINDING_HOST_BUTTON;
            src.index = event->gbutton.button;
            input_settings_feed_capture_source(&app->input_settings, src);
            return true;
        }
        /* The Controls page is open, drawn or not: a pad's buttons are tried there. B keeps its
           own meaning in the calibration and the mouse aiming settings, below. */
        if (use_next_ui && app->active_view == VIEW_CONTROLLER_SETTINGS &&
            (!player_pad_goes_back(next_ui, event) ||
             player_controls_buttons_shown(app))) {
            if (player_pad_goes_back(next_ui, event)) {
                nk_pad_hold_press(&s_pad_back_hold, event->gbutton.which, SDL_GetTicks());
            }
            return player_ui_nk_try_pad_button(next_ui, event);
        }
        if (use_next_ui && !(player_pad_goes_back(next_ui, event) &&
                             !player_view_is_library(app->active_view))) {
            return player_ui_nk_handle_event(next_ui, event);
        }
        if (player_pad_goes_back(next_ui, event) &&
            !player_view_is_library(app->active_view)) {
            if (!use_next_ui || app->active_view != VIEW_SETTINGS || !player_ui_nk_settings_back(next_ui))
                player_go_back(app, window, running, false);
        }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (event->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) s_pad_select_held = false;
        if (player_pad_goes_back(next_ui, event)) s_pad_back_hold.down = false;
        if (use_next_ui) return player_ui_nk_handle_event(next_ui, event);
        return false;
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
    case SDL_EVENT_PEN_MOTION:
    case SDL_EVENT_PEN_DOWN:
    case SDL_EVENT_PEN_UP:
        if (use_next_ui) return player_ui_nk_handle_event(next_ui, event);
        return false;
    /* Files dropped together arrive one event at a time between a begin and a
       complete: they are gathered, then opened in turn with one summary (#2007). */
    case SDL_EVENT_DROP_BEGIN:
        player_app_drop_begin(app);
        return true;
    case SDL_EVENT_DROP_FILE:
        {
            /* A host that sends no begin and complete delivers a lone file. */
            const bool in_batch = app->drop_active;
            if (event->drop.data) player_app_drop_add(app, event->drop.data);
            if (!in_batch) player_finish_drop(app, next_ui);
        }
        return true;
    case SDL_EVENT_DROP_COMPLETE:
        player_finish_drop(app, next_ui);
        return true;
    case SDL_EVENT_RENDER_DEVICE_RESET:
        /* Every texture is lost: the next UI's backend drops its own, whichever view
           is up, so it never draws from one after the reset. */
        return player_ui_nk_handle_event(next_ui, event);
    default:
        return false;
    }
}

static void player_ui_open_save_folder(PlayerApp *app, size_t title_index) {
    char path[NK_MAX_PATH];
    char reason[NK_MAX_PATH + 160];
    /* The title's old Memory Stick folder (#1883), or on a READY shared stick its
       PSP/SAVEDATA (#2744): player_app_open_save_folder_path. */
    if (app == NULL || title_index >= (size_t)app->game_count) return;
    if (!player_app_open_save_folder_path(app, (int)title_index, path, sizeof(path), reason,
                                          sizeof(reason))) {
        fprintf(stderr, "[PLAYER] The save folder could not be opened.\n");
        player_app_set_saves_error(
            app, "FOLDER_OPEN_FAILED", NK_UI_STR(ADAPTER_SAVES_FOLDER_ERROR_TITLE),
            reason[0] != '\0' ? reason : NK_UI_STR(ADAPTER_SAVES_FOLDER_ERROR),
            NK_UI_STR(ADAPTER_RECOVERY_BACK),
            app->active_view == VIEW_ERROR ? VIEW_LIBRARY : app->active_view);
        return;
    }
    if (!player_host_open_folder(path)) {
        fprintf(stderr, "[PLAYER] The save folder could not be opened: %s\n",
                SDL_GetError());
        player_app_set_folder_open_error(app, path, SDL_GetError());
    }
}

/* Open folder for the disc being added (#308): the folder its decrypted
   copies go in, made first so the file manager has something to show. */
static void player_ui_open_inspected_input_folder(PlayerApp *app) {
    const char *folder = app->wizard.preflight.input.folder;
    if (!folder[0]) return;
    (void)nk_platform_mkdir_p_private(folder);
    (void)player_app_request_open_folder(app, folder);
}

/* The setup wizard's controls. */
static void player_ui_wizard_apply(PlayerApp *app, PlayerUiWizardOp op) {
    switch (op) {
        case PLAYER_UI_WIZARD_CHECK_AGAIN:
            (void)player_app_recheck_inspected_disc(app);
            break;
        case PLAYER_UI_WIZARD_OPEN_INPUT_FOLDER:
            player_ui_open_inspected_input_folder(app);
            break;
        case PLAYER_UI_WIZARD_CHOOSE_FILES:
            (void)player_app_input_files_ask(app, -1);
            break;
        case PLAYER_UI_WIZARD_TEXT:
            player_app_cycle_text_size(app);
            break;
        case PLAYER_UI_WIZARD_AUTHENTIC:
        case PLAYER_UI_WIZARD_ENHANCED:
        case PLAYER_UI_WIZARD_ACE: {
            int i = player_app_find_added_game(app, &app->inspecting_game);
            bool ace = i >= 0 && player_app_title_play_mode(app, i) == PLAYER_PLAY_ACE;
            bool enhanced = op != PLAYER_UI_WIZARD_AUTHENTIC;
            bool selected = enhanced == (app->settings.enhanced.library == PLAYER_PLAY_ENHANCED);
            player_app_wizard_look(app, enhanced, op == PLAYER_UI_WIZARD_ACE ? !ace : !selected || ace);
            if (op != PLAYER_UI_WIZARD_ACE && selected) player_app_wizard_next(app);
            break;
        }
        case PLAYER_UI_WIZARD_EAST:
        case PLAYER_UI_WIZARD_SOUTH:
            if (app->settings.confirm_east != (op == PLAYER_UI_WIZARD_EAST))
                player_app_toggle_confirm_button(app);
            player_app_wizard_next(app);
            break;
        case PLAYER_UI_WIZARD_SKIP_BUILD:
        case PLAYER_UI_WIZARD_NEXT:
            if (app->wizard.step == WIZARD_STEP_INSPECT_VERIFY && !app->wizard.is_extracting &&
                !app->wizard.extraction_complete) {
                app->wizard.skip_build = op == PLAYER_UI_WIZARD_SKIP_BUILD;
                if (app->inspecting_game.is_experimental && !player_app_inspected_game_needs_staging(app)) {
                    player_app_wizard_add_experimental(app);
                    break;
                }
            }
            player_app_wizard_next(app);
            break;
        case PLAYER_UI_WIZARD_BACK:
            player_app_wizard_back(app);
            break;
        case PLAYER_UI_WIZARD_CANCEL:
            player_app_wizard_cancel(app);
            break;
        case PLAYER_UI_WIZARD_CHOOSE_ISO:
            app->request_file_picker = true;
            break;
        case PLAYER_UI_WIZARD_CHOOSE_DIFFERENT:
            player_app_finish_content_import(app, false);
            app->wizard.step = WIZARD_STEP_SELECT_GAME;
            app->request_file_picker = true;
            break;
        case PLAYER_UI_WIZARD_ADD_EXPERIMENTAL:
            player_app_wizard_add_experimental(app);
            break;
        case PLAYER_UI_WIZARD_FINISH: {
            int index = player_app_find_added_game(app, &app->inspecting_game);
            player_app_wizard_cancel(app);
            if (index >= 0) player_app_request_launch(app, index);
            break;
        }
        case PLAYER_UI_WIZARD_GO_TO_LIBRARY:
            if (app->active_view != VIEW_ERROR) player_app_wizard_cancel(app);
            break;
        case PLAYER_UI_WIZARD_NONE:
        default:
            break;
    }
}

#ifndef NK_PLAYER_BUILD_COMMIT
#define NK_PLAYER_BUILD_COMMIT ""
#endif

/* The version a report names: "v0.1.0", with the source commit when the
   build knows it. */
static const char *player_report_version(void) {
    static char version[64];
    if (!version[0]) {
        if (NK_PLAYER_BUILD_COMMIT[0]) {
            snprintf(version, sizeof(version), "v%s (commit %s)", NK_PLAYER_VERSION,
                     NK_PLAYER_BUILD_COMMIT);
        } else {
            snprintf(version, sizeof(version), "v%s", NK_PLAYER_VERSION);
        }
    }
    return version;
}

/* Opens a link in the user's browser, only ever from a click. The player itself
   makes no connection: the browser does, as for any link the user follows. The
   regression build prints the link instead, so no browser opens in a test. */
static void player_open_link(PlayerApp *app, const char *what, const char *url) {
    if (PLAYER_UI_TEST_BUILD) {
        (void)app;
        (void)what;
        player_ui_test_report_open_url(url);
        return;
    }
    if (!SDL_OpenURL(url)) {
        fprintf(stderr, "[PLAYER] %s could not be opened: %s\n", what, SDL_GetError());
        if (app) {
            player_dev_log_add(app, "error", "%s could not be opened (%s)", what,
                               SDL_GetError());
            /* Say so on screen, with the address to paste into a browser (#2007). */
            player_app_set_link_open_error(app, url, SDL_GetError());
        }
    }
}

/* Report this game, See existing reports and a known cause's issue: links to
   this project's GitHub, filled in from player_state's report link builder. */
static void player_ui_open_report_link(PlayerApp *app, PlayerUiActionKind kind,
                                       int game_index, const ErrorState *error) {
    char url[PLAYER_REPORT_URL_MAX + 1u];
    bool ok = false;
    const char *what = "The report page";
    if (game_index < 0 || game_index >= app->game_count) return;
    if (kind == PLAYER_UI_ACTION_ERROR_SEE_REPORTS) {
        what = "The reports page";
        ok = player_report_search_url(app->games[game_index].disc_id, url, sizeof(url));
    } else if (kind == PLAYER_UI_ACTION_ERROR_KNOWN_ISSUE) {
        what = "The issue page";
        ok = player_report_issue_url(player_error_known_issue(error), url, sizeof(url));
    } else {
        ok = player_app_report_url(app, game_index, error, player_report_version(),
                                   url, sizeof(url));
    }
    if (ok) player_open_link(app, what, url);
}

/* Copy details: the error card's report goes to the clipboard and nowhere else. */
static void player_ui_copy_error_details(PlayerApp *app) {
    char report[PLAYER_ERROR_DETAILS_MAX * 2 + 4096]; /* the sentence and the details */
    (void)player_app_format_error_report(app, player_report_version(), report, sizeof(report));
    bool copied = report[0] && SDL_SetClipboardText(report);
    player_ui_test_report_copied_details(copied, report);
    app->last_error.details_copied = copied;
    if (!copied) {
        player_dev_log_add(app, "error", "Copy details: the clipboard did not take the report (%s)",
                           SDL_GetError());
    }
}

/* The game-found card's controls. */
static void player_ui_disc_apply(PlayerApp *app, PlayerUiDiscOp op) {
    switch (op) {
        case PLAYER_UI_DISC_ADD:
            if (app->active_view == VIEW_SUPPORTED_TITLE) {
                /* A title that takes its data from the disc has its files set
                   up first by the wizard's staging worker; any other title is
                   saved directly. */
                if (!player_app_add_inspected_game(app)) {
                    player_app_set_library_write_error(app);
                }
            } else if (app->active_view == VIEW_EXPERIMENTAL_TITLE &&
                       player_preflight_blocking_check(&app->wizard.preflight) == NULL) {
                if (player_app_add_game(app, &app->inspecting_game)) {
                    player_app_show_added_game(app);
                } else {
                    player_app_set_library_write_error(app);
                }
            }
            break;
        case PLAYER_UI_DISC_BACK:
            player_app_set_view(app, VIEW_LIBRARY);
            break;
        case PLAYER_UI_DISC_CHOOSE_ANOTHER:
            app->request_file_picker = true;
            break;
        case PLAYER_UI_DISC_CHECK_AGAIN:
            (void)player_app_recheck_inspected_disc(app);
            break;
        case PLAYER_UI_DISC_OPEN_FOLDER:
            player_ui_open_inspected_input_folder(app);
            break;
        case PLAYER_UI_DISC_CHOOSE_FILES:
            (void)player_app_input_files_ask(app, -1);
            break;
        case PLAYER_UI_DISC_NONE:
        default:
            break;
    }
}

/* ---- Check for updates (update_check.h) -------------------------------------------
   One step at a time runs on a worker thread: the check, the download or the
   install. Each starts from a click, once at start when the user turned that on,
   or with a game's start while Online play is on (#5839); nothing retries or polls.
   The main loop picks up the result. */

typedef enum {
    PLAYER_UPDATE_JOB_CHECK,
    PLAYER_UPDATE_JOB_DOWNLOAD,
    PLAYER_UPDATE_JOB_INSTALL
} PlayerUpdateJobKind;

typedef struct {
    PlayerUpdateJobKind kind;
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt received_kib;
    PackageHttpOpen transport;   /* NULL: the native one */
    PackageHttpOptions http;     /* its cancel ends a request that waits on the network */
    NkUpdateRelease release;
    NkUpdateSigningKeys signing_keys;
    bool has_signing_keys;       /* false: the download fails closed, asking nothing */
    char downloads_dir[NK_MAX_PATH];
    char zip_path[NK_MAX_PATH];
    NkUpdateArchiveIdentity archive_identity;
    char install_dir[NK_MAX_PATH];
    char log_path[NK_MAX_PATH];
    bool ok;
    NkUpdateCheckResult check;
    bool download_good;          /* a check: zip_path is still the download of `release` */
    NkUpdateError error;
    uint64_t ended_ms;           /* on the job's own thread */
    PlayerUpdatePhase before;    /* what a failed check of a launch goes back to */
    bool went_offline;           /* Go offline ended it, even if that is off again by now */
} PlayerUpdateJob;

static PlayerUpdateJob *s_update_job;

/* Android ends the player to install an update, and its downloads folder is the app's own, where
   nobody else can clear up. So the new version removes the APK it came from when it starts.
   Elsewhere the download is the user's file and stays. */
static void player_update_clean_up(const PlayerApp *app) {
    char data_dir[NK_MAX_PATH];
    char downloads_dir[NK_MAX_PATH];
    if (nk_platform_host_kind() != NK_HOST_ANDROID ||
        !nk_platform_get_path(NK_PATH_DATA, data_dir, sizeof(data_dir)) ||
        snprintf(downloads_dir, sizeof(downloads_dir), "%s%cdownloads", data_dir,
                 nk_platform_path_separator()) >= (int)sizeof(downloads_dir)) {
        return;
    }
    (void)nk_update_remove_installed_apks(downloads_dir, app->player_version);
}

/* The two keys update signatures are checked with: the ones built into this player
   (update_check.h). The regression build takes TEST-ONLY keys from
   NK_UI_TEST_UPDATE_DIR's update_signing_key.pub and update_signing_key_pq.pub when
   the test wrote them, so its synthetic releases can be signed (player_ui_test.c);
   without those files it uses the built-in keys too. */
static bool player_update_signing_keys(NkUpdateSigningKeys *out) {
    bool test_keys_handled = false;
    bool test_keys_ok = player_ui_test_update_signing_keys(out, &test_keys_handled);
    if (test_keys_handled) return test_keys_ok;
    return nk_update_builtin_signing_keys(out);
}

static bool player_update_progress(void *context, uint64_t received, uint64_t expected) {
    PlayerUpdateJob *job = (PlayerUpdateJob *)context;
    (void)expected;
    SDL_SetAtomicInt(&job->received_kib, (int)(received / 1024u));
    return SDL_GetAtomicInt(&job->cancel) == 0;
}

static void player_update_job_free(PlayerUpdateJob *job) {
    if (!job) return;
    package_http_cancel_destroy(job->http.cancel);
    free(job);
}

static int SDLCALL player_update_thread_main(void *userdata) {
    PlayerUpdateJob *job = (PlayerUpdateJob *)userdata;
    switch (job->kind) {
        case PLAYER_UPDATE_JOB_CHECK:
            /* NULL: this build's platform, on the Early Release channel. */
            job->ok = nk_update_check(NULL, job->transport, &job->http,
                                      NK_PLAYER_VERSION, &job->check, &job->error);
            /* The download an earlier step left, checked as Install checks it again. */
            job->download_good = job->zip_path[0] != '\0' &&
                                 nk_update_download_unchanged(job->zip_path, &job->archive_identity);
            break;
        case PLAYER_UPDATE_JOB_DOWNLOAD:
            job->ok = nk_update_download(job->transport, &job->http, &job->release,
                                         job->has_signing_keys ? &job->signing_keys : NULL,
                                         job->downloads_dir, player_update_progress, job,
                                         job->zip_path, sizeof(job->zip_path),
                                         &job->archive_identity, &job->error);
            break;
        case PLAYER_UPDATE_JOB_INSTALL:
            job->ok = nk_update_install(job->zip_path, job->install_dir,
                                        job->log_path[0] ? job->log_path : NULL,
                                        &job->archive_identity, &job->error);
            break;
    }
    job->ended_ms = SDL_GetTicks();
    if (player_worker_ends_alone(&job->done)) player_update_job_free(job);
    return 0;
}

/* Ends the job's request now, one waiting inside a read included (#5211). The flag comes first:
   the job's thread asks player_update_progress why its request failed. */
static void player_update_cancel(PlayerUpdateJob *job) {
    SDL_SetAtomicInt(&job->cancel, 1);
    package_http_cancel(job->http.cancel);
}

static void player_update_fail(PlayerApp *app, PlayerUpdatePhase step, const char *code,
                               const char *title, const char *message) {
    snprintf(app->update.error.code, sizeof(app->update.error.code), "%s", code);
    snprintf(app->update.error.title, sizeof(app->update.error.title), "%s", title);
    snprintf(app->update.error.message, sizeof(app->update.error.message), "%s", message);
    app->update.failed_step = step;
    app->update.phase = PLAYER_UPDATE_FAILED;
}

static void player_update_start(PlayerApp *app, PlayerUpdateJobKind kind) {
    PlayerUpdateJob *job;
    PlayerUpdatePhase step = kind == PLAYER_UPDATE_JOB_CHECK ? PLAYER_UPDATE_CHECKING
                           : kind == PLAYER_UPDATE_JOB_DOWNLOAD ? PLAYER_UPDATE_DOWNLOADING
                                                                : PLAYER_UPDATE_INSTALLING;
    char data_dir[NK_MAX_PATH];
    char log_dir[NK_MAX_PATH];
    if (s_update_job != NULL) return;   /* one step at a time */
    if (nk_offline() && kind != PLAYER_UPDATE_JOB_INSTALL) return;
    if (kind != PLAYER_UPDATE_JOB_CHECK) {
        /* A copy the Windows installer put in place updates through the next Setup, never a ZIP. */
        NkUpdateError refused;
        if (nk_update_refuse_for_setup_copy(app->install_root, &refused)) {
            player_dev_log_add(app, "update", "%s: %s", refused.code, refused.message);
            player_update_fail(app, step, refused.code, refused.title, refused.message);
            return;
        }
    }
    job = (PlayerUpdateJob *)calloc(1, sizeof(*job));
    if (job) job->http.cancel = package_http_cancel_create();
    if (!job || !job->http.cancel) {
        player_update_job_free(job);
        player_update_fail(app, step, "UPDATE_START_FAILED", "Couldn't start",
                           "Nakagawa couldn't start this step. Restart it and try again.");
        return;
    }
    job->kind = kind;
    job->transport = player_ui_test_update_transport();
    job->release = app->update.check.newest;
    job->has_signing_keys = player_update_signing_keys(&job->signing_keys);
    /* A download that is unpacked is done with: a check does not keep it, or the page would offer
       an Install that ends in "Already unpacked". */
    if (kind != PLAYER_UPDATE_JOB_CHECK || !app->update.install_dir[0]) {
        memcpy(job->zip_path, app->update.zip_path, sizeof(job->zip_path));
        job->archive_identity = app->update.archive_identity;
    }
    if (kind == PLAYER_UPDATE_JOB_DOWNLOAD &&
        (!nk_platform_get_path(NK_PATH_DATA, data_dir, sizeof(data_dir)) ||
         snprintf(job->downloads_dir, sizeof(job->downloads_dir), "%s%cdownloads", data_dir,
                  nk_platform_path_separator()) >= (int)sizeof(job->downloads_dir))) {
        player_update_job_free(job);
        player_update_fail(app, step, "DATA_DIR_UNAVAILABLE", NK_UI_STR(UPDATE_SAVE_FAILED_TITLE),
                           NK_UI_STR(UPDATE_SAVE_FAILED_BODY));
        return;
    }
    /* Only a desktop install needs an unpacker and a destination. */
    const bool unpacks = kind == PLAYER_UPDATE_JOB_INSTALL && nk_platform_host_kind() != NK_HOST_ANDROID;
    if (unpacks && (!nk_platform_get_path(NK_PATH_LOGS, log_dir, sizeof(log_dir)) ||
                    snprintf(job->log_path, sizeof(job->log_path), "%s%cupdate-install.log", log_dir,
                             nk_platform_path_separator()) >= (int)sizeof(job->log_path))) {
        job->log_path[0] = '\0';   /* the unpacker's output then goes nowhere */
    }
    /* A portable copy's downloads folder is inside the data the player copies into the
       new version, so that version goes beside this copy instead (#4583). */
    if (unpacks && player_app_uses_portable_data(app) &&
        !nk_update_portable_install_folder(app->install_root, job->release.zip_name,
                                           job->install_dir, sizeof(job->install_dir))) {
        player_update_job_free(job);
        player_update_fail(app, step, "UPDATE_INSTALL_PATH", "Couldn't install",
                           nk_platform_host_kind() == NK_HOST_WINDOWS
                               ? "Nakagawa couldn't choose a folder beside this portable copy for "
                                 "the new version. Unpack the ZIP yourself, outside this copy's "
                                 "data folder."
                               : "Nakagawa couldn't choose a folder beside this portable copy for "
                                 "the new version. Unpack the archive yourself, outside this "
                                 "copy's data folder.");
        return;
    }
    if (unpacks && !player_app_uses_portable_data(app) &&
        (!player_path_parent_folder(job->zip_path, job->downloads_dir, sizeof(job->downloads_dir)) ||
         !nk_update_install_folder(app->install_root, job->downloads_dir, job->release.zip_name,
                                   job->install_dir, sizeof(job->install_dir)))) {
        player_update_job_free(job);
        player_update_fail(app, step, "UPDATE_INSTALL_PATH", "Couldn't install",
                           nk_platform_host_kind() == NK_HOST_WINDOWS
                               ? "The new version's folder path is too long. Unpack the "
                                 "ZIP yourself."
                               : "The new version's folder path is too long. Unpack the "
                                 "archive yourself.");
        return;
    }
    job->thread = SDL_CreateThread(player_update_thread_main, "nakagawa-update", job);
    if (!job->thread) {
        player_update_job_free(job);
        player_update_fail(app, step, "UPDATE_START_FAILED", "Couldn't start",
                           "Nakagawa couldn't start this step. Restart it and try again.");
        return;
    }
    s_update_job = job;
    job->before = app->update.phase;
    app->update.phase = step;
    memset(&app->update.error, 0, sizeof(app->update.error));
    app->update.received_bytes = 0;
    app->update.notice = false;
    if (kind == PLAYER_UPDATE_JOB_CHECK) {
        app->update.asked = true;
        app->update.asked_ms = SDL_GetTicks();
        if (!app->update.from_launch) memset(&app->update.check, 0, sizeof(app->update.check));
        app->update.can_verify = job->has_signing_keys;
        app->update.zip_path[0] = '\0';
        memset(&app->update.archive_identity, 0, sizeof(app->update.archive_identity));
        app->update.install_dir[0] = '\0';
    }
    player_dev_log_add(app, "update", "%s started",
                       kind == PLAYER_UPDATE_JOB_CHECK ? "check for updates"
                       : kind == PLAYER_UPDATE_JOB_DOWNLOAD ? "update download" : "update install");
}

/* Whether a finished check leaves the download made before it (#5920): the file is as it was
   checked, and the newest release still lists that file or the check failed. A newer
   release, a replaced file or a release taken back forgets it. */
static bool player_update_keeps_download(const PlayerUpdateJob *job) {
    const NkUpdateRelease *newest = &job->check.newest;
    if (job->kind != PLAYER_UPDATE_JOB_CHECK || !job->download_good) return false;
    if (!job->ok) return true;
    return job->check.newer && newest->has_zip && strcmp(newest->tag, job->release.tag) == 0 &&
           strcmp(newest->zip_name, job->release.zip_name) == 0 &&
           newest->zip_size == job->archive_identity.size_bytes &&
           (!newest->zip_digest[0] ||
            strcmp(newest->zip_digest, job->archive_identity.sha256) == 0);
}

/* The main loop's half: progress, then the finished step's result. */
static void player_update_poll(PlayerApp *app) {
    PlayerUpdateJob *job = s_update_job;
    if (!job) return;
    if (job->kind == PLAYER_UPDATE_JOB_DOWNLOAD) {
        app->update.received_bytes = (uint64_t)SDL_GetAtomicInt(&job->received_kib) * 1024u;
    }
    if (!SDL_GetAtomicInt(&job->done)) return;
    SDL_WaitThread(job->thread, NULL);
    s_update_job = NULL;
    if (job->kind == PLAYER_UPDATE_JOB_CHECK) app->update.answered_ms = job->ended_ms;
    if (!job->ok) {
        player_dev_log_add(app, "update", "%s: %s%s%s", job->error.code, job->error.message,
                           job->error.detail[0] ? " Transport: " : "", job->error.detail);
    }
    if (player_update_keeps_download(job)) {
        /* As the download left it, so the page offers Install, which checks the file once more. */
        if (job->ok) app->update.check = job->check;
        else app->update.check.newest = job->release;
        app->update.check.newer = true;
        snprintf(app->update.zip_path, sizeof(app->update.zip_path), "%s", job->zip_path);
        app->update.archive_identity = job->archive_identity;
        app->update.received_bytes = job->release.zip_size;
        app->update.phase = PLAYER_UPDATE_DOWNLOADED;
        player_dev_log_add(app, "update", "the download of %s is kept", job->release.tag);
    } else if (!job->ok) {
        if ((job->went_offline || nk_offline()) && job->kind != PLAYER_UPDATE_JOB_INSTALL) {
            /* Ended by Go offline: no failure, and the page is as it was before the click, or
               before the check that a game's start began. */
            app->update.phase = player_update_phase_after_go_offline(
                &app->update, job->kind == PLAYER_UPDATE_JOB_CHECK, job->before);
        } else if (job->kind == PLAYER_UPDATE_JOB_CHECK && app->update.from_start) {
            /* The check at start never shows a failure; Check for updates does. */
            app->update.phase = PLAYER_UPDATE_IDLE;
        } else if (job->kind == PLAYER_UPDATE_JOB_CHECK && app->update.from_launch) {
            app->update.phase = job->before;   /* the game starts; the page is as it was */
        } else {
            app->update.error = job->error;
            if (nk_update_error_distrusts_release(job->error.code)) {
                snprintf(app->update.refused_tag, sizeof(app->update.refused_tag), "%s",
                         job->release.tag);
            }
            app->update.failed_step = job->kind == PLAYER_UPDATE_JOB_CHECK
                ? PLAYER_UPDATE_CHECKING
                : job->kind == PLAYER_UPDATE_JOB_DOWNLOAD ? PLAYER_UPDATE_DOWNLOADING
                                                          : PLAYER_UPDATE_INSTALLING;
            app->update.phase = job->kind == PLAYER_UPDATE_JOB_INSTALL && job->error.retry_install
                ? PLAYER_UPDATE_DOWNLOADED : PLAYER_UPDATE_FAILED;
            if (job->kind == PLAYER_UPDATE_JOB_INSTALL &&
                !nk_update_error_leaves_checked_download(job->error.code)) {
                app->update.zip_path[0] = '\0';
                memset(&app->update.archive_identity, 0, sizeof(app->update.archive_identity));
                if (nk_platform_host_kind() == NK_HOST_ANDROID) {
                    app->update.phase = PLAYER_UPDATE_AVAILABLE;
                }
            }
        }
    } else if (job->kind == PLAYER_UPDATE_JOB_CHECK) {
        app->update.check = job->check;
        app->update.phase = job->check.newer ? PLAYER_UPDATE_AVAILABLE : PLAYER_UPDATE_CURRENT;
        app->update.notice = app->update.from_start && job->check.newer;
        player_dev_log_add(app, "update", "newest release %s; this is %s",
                           job->check.newest.tag, NK_PLAYER_VERSION);
    } else if (job->kind == PLAYER_UPDATE_JOB_DOWNLOAD) {
        app->update.refused_tag[0] = '\0';
        memcpy(app->update.zip_path, job->zip_path, sizeof(app->update.zip_path));
        app->update.archive_identity = job->archive_identity;
        app->update.received_bytes = job->release.zip_size;
        app->update.phase = PLAYER_UPDATE_DOWNLOADED;
    } else {
        snprintf(app->update.install_dir, sizeof(app->update.install_dir), "%s",
                 job->install_dir);
        app->update.phase = PLAYER_UPDATE_INSTALLED;
    }
    app->update.from_start = false;
    app->update.from_launch = false;
    player_update_job_free(job);
}

/* Closing the player never waits on GitHub: a running step is told to stop. */
static void player_update_shutdown(void) {
    if (!s_update_job) return;
    player_update_cancel(s_update_job);
    if (!player_worker_left(s_update_job->thread, &s_update_job->done)) player_update_job_free(s_update_job);
    s_update_job = NULL;
}

/* About news (#4897). The worker owns its response and never touches the app.
 * A detached worker and the UI each release one reference, so even shutdown
 * during DNS or a blocked read needs no join. */
typedef struct PlayerNewsJob {
    SDL_AtomicInt refs;
    SDL_AtomicInt done;
    PackageHttpCancel *cancel;
    PackageHttpOpen transport;
    NkNewsFeed feed;
    NkNewsStatus status;
} PlayerNewsJob;

static void player_news_release(PlayerNewsJob *job) {
    if (SDL_AtomicDecRef(&job->refs)) {
        package_http_cancel_destroy(job->cancel);
        free(job);
    }
}

/* Make exactly one anonymous GET. Do not follow a redirect, even within the
 * allowed host. */
static bool player_news_native_get(void *options, const char *url, const char *allowed_host,
                                   PackageHttpResponse *response) {
    return allowed_host && strcmp(allowed_host, NK_NEWS_HOST) == 0 &&
           package_builder_native_transport_request(options, url, NK_NEWS_HOST,
                                                    "GET", NULL, NULL, 0u, response);
}

static int SDLCALL player_news_thread(void *context) {
    PlayerNewsJob *job = context;
    PackageHttpOptions options = {NK_NEWS_USER_AGENT, job->cancel};
    job->status = nk_news_fetch(job->transport, &options, &job->feed, NULL, 0);
    SDL_SetAtomicInt(&job->done, 1);
    player_news_release(job);
    return 0;
}

static void player_news_failed(PlayerApp *app, NkNewsStatus status) {
    /* A failed Refresh shows no older headlines under its error line (#5061). */
    memset(&app->news_feed, 0, sizeof(app->news_feed));
    app->news_state = NK_NEWS_FAILED;
    SDL_strlcpy(app->news_error, NK_UI_STR(ABOUT_NEWS_FAILED), sizeof(app->news_error));
    player_dev_log_add(app, "news", "%s", nk_news_status_name(status));
}

static void player_news_start(PlayerApp *app) {
    /* A build with no transport makes no request and logs no unreachable network (#5061). */
    if (!app->news_available || !app->settings.online_news || nk_offline() ||
        app->news_state != NK_NEWS_IDLE ||
        app->news_job) {
        return;
    }
    PlayerNewsJob *job = calloc(1, sizeof(*job));
    SDL_Thread *thread = NULL;
    if (job) {
        job->transport = player_ui_test_news_transport();
        if (!job->transport) {
            job->cancel = package_http_cancel_create();
            if (job->cancel) job->transport = player_news_native_get;
        }
        if (job->transport) {
            SDL_SetAtomicInt(&job->refs, 2);
            thread = SDL_CreateThread(player_news_thread, "nakagawa-news", job);
        }
    }
    if (!thread) {
        if (job) package_http_cancel_destroy(job->cancel);
        free(job);
        player_news_failed(app, NK_NEWS_NOT_REACHED);
        return;
    }
    SDL_DetachThread(thread);
    app->news_job = job;
    app->news_error[0] = '\0';
    app->news_state = NK_NEWS_LOADING;
}

static void player_news_clear(PlayerApp *app) {
    if (app->news_job) package_http_cancel(app->news_job->cancel);
    memset(&app->news_feed, 0, sizeof(app->news_feed));
    app->news_error[0] = '\0';
    app->news_state = NK_NEWS_IDLE;
}

static void player_news_poll(PlayerApp *app) {
    PlayerNewsJob *job = app->news_job;
    if (!job || !SDL_GetAtomicInt(&job->done)) return;
    /* Off leaves a cancelled job in the slot until it finishes. Even a quick
     * off/on cannot publish its result or start a second concurrent request. */
    if (app->news_state == NK_NEWS_LOADING && app->settings.online_news) {
        if (job->status == NK_NEWS_OK) {
            app->news_feed = job->feed;
            app->news_state = NK_NEWS_READY;
        } else {
            player_news_failed(app, job->status);
        }
    }
    app->news_job = NULL;
    player_news_release(job);
}

static void player_news_shutdown(PlayerApp *app) {
    player_news_clear(app);
    if (app->news_job) player_news_release(app->news_job);
    app->news_job = NULL;
}

/* Cheat database (#2639). Opening the page performs no HTTP. Each button owns
   one job; the first job can only prepare the confirmation for the second. */
typedef enum {
    PLAYER_CHEAT_DB_LIST,
    PLAYER_CHEAT_DB_DOWNLOAD,
    PLAYER_CHEAT_DB_IMPORT
} PlayerCheatDbJobKind;

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancelled;
    PackageHttpCancel *http_cancel;
    PlayerCheatDbJobKind kind;
    PackageHttpOpen transport;
    NkCheatDbSources sources;
    NkCheatDbSource source;
    char import_path[NK_MAX_PATH];
    char destination[NK_MAX_PATH];
    char error[256];
    bool replace;
    NkCheatDbCounts counts;
    NkCheatDbStatus result;
} PlayerCheatDbJob;

static PlayerCheatDbJob *s_cheat_db_job;
static char s_cheat_db_pick[NK_MAX_PATH];
static SDL_AtomicInt s_cheat_db_pick_result;

static bool player_cheat_db_native_get(void *options, const char *url, const char *allowed_host,
                                      PackageHttpResponse *response) {
    /* One anonymous download per click. A redirect to a full https:// address on
       raw.githubusercontent.com is followed, so a moved list or database still arrives; any
       other comes back unfollowed, and cheat_db.c refuses it by name (#5244). */
    return allowed_host && strcmp(allowed_host, NK_CHEAT_DB_HOST) == 0 &&
           package_builder_native_transport_get_following(options, url, NK_CHEAT_DB_HOST,
                                                          response);
}

static bool player_cheat_db_cancelled(void *context) {
    PlayerCheatDbJob *job = (PlayerCheatDbJob *)context;
    return SDL_GetAtomicInt(&job->cancelled) != 0;
}

static bool player_cheat_db_consume(void *context, const char *path, const char *name,
                                    char *error, size_t error_size) {
    PlayerCheatDbJob *job = (PlayerCheatDbJob *)context;
    (void)name;
    job->result = nk_cheat_db_import_file(path, job->destination, job->replace, &job->counts,
                                         error, error_size);
    return job->result == NK_CHEAT_DB_OK;
}

/* Use my own file. A file on Android is a document address (content://), which no file call
   opens: its bytes are copied into a private folder, imported from there, and the copy goes. */
static void player_cheat_db_import(PlayerCheatDbJob *job) {
    if (!player_stage_is_content_uri(job->import_path)) {
        job->result = nk_cheat_db_import_file(job->import_path, job->destination, job->replace,
                                             &job->counts, job->error, sizeof(job->error));
        return;
    }
    char root[NK_MAX_PATH], dir[NK_MAX_PATH], why[sizeof(job->error)] = "";
    const char sep = nk_platform_path_separator();
    PlayerStageImportOptions options = {
        .max_bytes = NK_CHEATS_MAX_FILE_BYTES,
        .too_large = PLAYER_STAGE_IMPORT_TOO_LARGE,
        .cancelled = player_cheat_db_cancelled,
        .consume = player_cheat_db_consume,
        .callback_ctx = job,
    };
    job->result = NK_CHEAT_DB_IO_ERROR;
    int n = nk_platform_get_app_data_dir(root, sizeof(root))
        ? snprintf(dir, sizeof(dir), "%s%cimports%ccheat-file", root, sep, sep) : -1;
    if (n <= 0 || (size_t)n >= sizeof(dir)) {
        snprintf(why, sizeof(why), "the imports folder could not be found");
    } else if (player_host_import_content_uri(job->import_path, dir, false, options, NULL, 0u,
                                              NULL, NULL, 0u, why, sizeof(why))) {
        return;
    }
    if (job->result == NK_CHEAT_DB_OK || strncmp(why, "CHEAT_DB_", 9) == 0) {
        /* The database was read: either it was refused, whose reason names its code, or it is
           in place and only the copy could not be deleted, which the next import does. */
        if (job->result == NK_CHEAT_DB_OK) fprintf(stderr, "[PLAYER] CHEAT_DB_COPY_LEFT: %s\n", why);
        else snprintf(job->error, sizeof(job->error), "%s", why);
        return;
    }
    if (player_cheat_db_cancelled(job)) job->result = NK_CHEAT_DB_CANCELLED;
    else if (strcmp(why, PLAYER_STAGE_IMPORT_TOO_LARGE) == 0) job->result = NK_CHEAT_DB_TOO_LARGE;
    snprintf(job->error, sizeof(job->error), "%s: %.200s", nk_cheat_db_status_name(job->result), why);
}

static int SDLCALL player_cheat_db_thread(void *context) {
    PlayerCheatDbJob *job = (PlayerCheatDbJob *)context;
    PackageHttpOptions options = {NK_CHEAT_DB_USER_AGENT, job->http_cancel};
    switch (job->kind) {
        case PLAYER_CHEAT_DB_LIST:
            job->result = nk_cheat_db_fetch_sources(job->transport, &options, &job->sources,
                                                  job->error, sizeof(job->error));
            break;
        case PLAYER_CHEAT_DB_DOWNLOAD:
            job->result = nk_cheat_db_download(job->transport, &options, &job->source,
                                              job->destination, job->replace,
                                              player_cheat_db_cancelled, job,
                                              &job->counts, job->error, sizeof(job->error));
            break;
        case PLAYER_CHEAT_DB_IMPORT:
            player_cheat_db_import(job);
            break;
    }
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

/* The page's first line: whether a database is installed, and from when. */
static void player_cheat_db_refresh_installed(PlayerApp *app) {
    char root[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    app->cheat_db.installed[0] = '\0';
    if (nk_platform_get_app_data_dir(root, sizeof(root)) &&
        nk_cheat_db_path(root, path, sizeof(path))) {
        (void)nk_cheat_db_installed_on(path, app->cheat_db.installed,
                                       sizeof(app->cheat_db.installed));
    }
}

/* The result line, in plain words; the status's name and reason stay a detail beside it. */
static void player_cheat_db_say(PlayerApp *app, NkCheatDbStatus status,
                                const NkCheatDbCounts *counts, const char *detail) {
    nk_cheat_db_result_text(status, counts, app->cheat_db.status, sizeof(app->cheat_db.status));
    snprintf(app->cheat_db.detail, sizeof(app->cheat_db.detail), "%s",
             status == NK_CHEAT_DB_OK || !detail ? "" : detail);
    app->cheat_db.status_ok = status == NK_CHEAT_DB_OK;
}

static void player_cheat_db_clear_status(PlayerApp *app) {
    app->cheat_db.status[0] = '\0';
    app->cheat_db.detail[0] = '\0';
    app->cheat_db.status_ok = false;
}

static void player_cheat_db_open(PlayerApp *app) {
    app->cheat_db.download_available = player_ui_test_cheat_db_transport() != NULL ||
                                       package_builder_native_transport() != NULL;
    /* A result already shown is not repeated on a later visit. One that arrived while the page
       was closed is shown once (player_cheat_db_show); a job still running keeps its own line
       and its own Cancel or Back. */
    if (!app->cheat_db.busy && app->cheat_db.status_seen) player_cheat_db_clear_status(app);
    player_cheat_db_refresh_installed(app);
    player_app_set_view(app, app->cheat_db.busy ? VIEW_CHEAT_DB_BUSY : VIEW_CHEAT_DB);
}

static void player_cheat_db_cancel_job(PlayerCheatDbJob *job) {
    SDL_SetAtomicInt(&job->cancelled, 1);
    package_http_cancel(job->http_cancel);
}

static void player_cheat_db_close(PlayerApp *app) {
    if (app->active_view == VIEW_CHEAT_DB_CONFIRM) {
        memset(&app->cheat_db.source, 0, sizeof(app->cheat_db.source));
        app->cheat_db.import_path[0] = '\0';
        player_cheat_db_clear_status(app);
        player_app_set_view(app, VIEW_CHEAT_DB);
    } else if (app->active_view == VIEW_CHEAT_DB_BUSY &&
               s_cheat_db_job && s_cheat_db_job->kind == PLAYER_CHEAT_DB_LIST) {
        /* The list cannot change files. Cancel before confirming a database to install. */
        player_cheat_db_cancel_job(s_cheat_db_job);
    } else if (!app->cheat_db.picking) {
        /* After confirmation, Back leaves the accepted file operation to finish. */
        player_app_set_view(app, VIEW_ONLINE_SETTINGS);
    }
}

static void player_cheat_db_start(PlayerApp *app, PlayerCheatDbJobKind kind) {
    if (s_cheat_db_job || app->cheat_db.picking) return;
    if (nk_offline() && kind != PLAYER_CHEAT_DB_IMPORT) {
        player_app_set_view(app, VIEW_CHEAT_DB);
        return;
    }
    PlayerCheatDbJob *job = (PlayerCheatDbJob *)calloc(1, sizeof(*job));
    if (job) {
        job->kind = kind;
        if (kind != PLAYER_CHEAT_DB_IMPORT) {
            job->transport = player_ui_test_cheat_db_transport();
            if (!job->transport) {
                job->http_cancel = package_http_cancel_create();
                if (job->http_cancel) job->transport = player_cheat_db_native_get;
            }
        }
        if (kind != PLAYER_CHEAT_DB_LIST) {
            job->source = app->cheat_db.source;
            memcpy(job->import_path, app->cheat_db.import_path, sizeof(job->import_path));
            memcpy(job->destination, app->cheat_db.destination, sizeof(job->destination));
            job->replace = app->cheat_db.replace;
        }
        if (kind == PLAYER_CHEAT_DB_IMPORT || job->transport) {
            job->thread = SDL_CreateThread(player_cheat_db_thread, "nakagawa-cheat-db", job);
        }
    }
    if (!job || !job->thread) {
        if (job) package_http_cancel_destroy(job->http_cancel);
        free(job);
        player_cheat_db_say(app, NK_CHEAT_DB_IO_ERROR, NULL,
                            "CHEAT_DB_IO_ERROR: the database worker could not start.");
        player_app_set_view(app, VIEW_CHEAT_DB);
        return;
    }
    s_cheat_db_job = job;
    app->cheat_db.busy = true;
    app->cheat_db.fetching_sources = kind == PLAYER_CHEAT_DB_LIST;
    app->cheat_db.detail[0] = '\0';
    app->cheat_db.status_ok = false;
    snprintf(app->cheat_db.status, sizeof(app->cheat_db.status), "%s",
             kind == PLAYER_CHEAT_DB_LIST ? NK_UI_STR(SETTINGS_CHEAT_DB_LIST_BUSY) :
             kind == PLAYER_CHEAT_DB_DOWNLOAD ? NK_UI_STR(SETTINGS_CHEAT_DB_FILE_BUSY) :
                                               NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT_BUSY));
    player_app_set_view(app, VIEW_CHEAT_DB_BUSY);
}

static bool player_cheat_db_prepare_confirmation(PlayerApp *app) {
    char root[NK_MAX_PATH];
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !nk_cheat_db_path(root, app->cheat_db.destination, sizeof(app->cheat_db.destination))) {
        player_cheat_db_say(app, NK_CHEAT_DB_IO_ERROR, NULL,
                            "CHEAT_DB_IO_ERROR: the destination could not be resolved.");
        return false;
    }
    app->cheat_db.replace = nk_platform_file_exists(app->cheat_db.destination);
    player_app_set_view(app, VIEW_CHEAT_DB_CONFIRM);
    return true;
}

/* What a job or the file picker left for the page, once the page shows: its result line, or the
   question about the database found or the file chosen. */
static void player_cheat_db_show(PlayerApp *app) {
    if (app->active_view == VIEW_CHEAT_DB_BUSY && !s_cheat_db_job) {
        player_app_set_view(app, VIEW_CHEAT_DB);
    }
    if (app->active_view != VIEW_CHEAT_DB) return;
    app->cheat_db.status_seen = true;
    if (app->cheat_db.confirm_waiting) {
        app->cheat_db.confirm_waiting = false;
        (void)player_cheat_db_prepare_confirmation(app);
    }
}

/* Takes a finished job whichever page shows: the result waits for player_cheat_db_show. */
static void player_cheat_db_poll(PlayerApp *app) {
    PlayerCheatDbJob *job = s_cheat_db_job;
    if (!job || !SDL_GetAtomicInt(&job->done)) return;
    SDL_WaitThread(job->thread, NULL);
    s_cheat_db_job = NULL;
    app->cheat_db.busy = false;
    app->cheat_db.fetching_sources = false;
    app->cheat_db.status_seen = false;
    if (job->kind != PLAYER_CHEAT_DB_LIST) {
        player_cheat_db_say(app, job->result, &job->counts, job->error);
        if (job->result == NK_CHEAT_DB_OK) {
            app->cheat_db.installs++;
            player_app_cheat_db_replaced(app, job->kind == PLAYER_CHEAT_DB_DOWNLOAD);
        }
        player_cheat_db_refresh_installed(app);
    } else if (player_cheat_db_cancelled(job)) {
        player_cheat_db_clear_status(app);
    } else if (job->result != NK_CHEAT_DB_OK) {
        player_cheat_db_say(app, job->result, NULL, job->error);
    } else {
        /* The source list is ordered. Confirm the first source before using its URL. */
        player_cheat_db_clear_status(app);
        app->cheat_db.source = job->sources.sources[0];
        app->cheat_db.import_path[0] = '\0';
        app->cheat_db.confirm_waiting = true;
    }
    package_http_cancel_destroy(job->http_cancel);
    free(job);
}

static void player_cheat_db_shutdown(void) {
    PlayerCheatDbJob *job = s_cheat_db_job;
    if (!job) return;
    player_cheat_db_cancel_job(job);
    SDL_WaitThread(job->thread, NULL);
    package_http_cancel_destroy(job->http_cancel);
    free(job);
    s_cheat_db_job = NULL;
}

static void SDLCALL player_cheat_db_file_picked(void *userdata, const char *const *files,
                                               int filter) {
    (void)userdata;
    (void)filter;
    int result = files ? 2 : 3;
    if (files && files[0]) {
        if (strlen(files[0]) < sizeof(s_cheat_db_pick)) {
            snprintf(s_cheat_db_pick, sizeof(s_cheat_db_pick), "%s", files[0]);
            result = 1;
        } else {
            result = 3;
        }
    }
    SDL_SetAtomicInt(&s_cheat_db_pick_result, result);
}

static void player_cheat_db_poll_picker(PlayerApp *app) {
    int result = SDL_GetAtomicInt(&s_cheat_db_pick_result);
    if (!result) return;
    SDL_SetAtomicInt(&s_cheat_db_pick_result, 0);
    app->cheat_db.picking = false;
    if (result == 1) {
        memcpy(app->cheat_db.import_path, s_cheat_db_pick, sizeof(app->cheat_db.import_path));
        app->cheat_db.confirm_waiting = true;
    } else if (result == 3) {
        app->cheat_db.status_seen = false;
        player_cheat_db_say(app, NK_CHEAT_DB_IO_ERROR, NULL,
                            "CHEAT_DB_IO_ERROR: the file picker could not read the selected path.");
    }
    player_cheat_db_show(app);
}

/* Online play (#1139): the server picker's list and the console ID.

   The list is PPSSPP's public list of ad hoc servers. It is downloaded (nk_adhoc_list_fetch,
   HTTPS through the player's own transport) only while Online play is on, only when the picker
   opens or Refresh is chosen, on a worker thread; the result is kept for this session only.
   A failed refresh keeps the previous list. Picking a server only opens its consent card. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    PackageHttpOpen transport;   /* NULL: the native one */
    NkAdhocServerList list;
    NkAdhocListStatus status;
    char log[2048];              /* the worker's log lines, added to the developer log after */
} PlayerAdhocListJob;

static PlayerAdhocListJob *s_adhoc_list_job;

static void player_adhoc_list_app_log(void *context, const char *line) {
    player_dev_log_add((PlayerApp *)context, "online play", "%s", line);
}

/* The worker cannot touch the developer log: its lines wait in the job. */
static void player_adhoc_list_job_log(void *context, const char *line) {
    PlayerAdhocListJob *job = (PlayerAdhocListJob *)context;
    size_t used = strlen(job->log);
    if (used + 2u < sizeof(job->log)) {
        snprintf(job->log + used, sizeof(job->log) - used, "%s\n", line);
    }
}

/* The shipped servers are listed first: the list's copy of one of them is left out. */
static void player_adhoc_list_drop_presets(NkAdhocServerList *list) {
    size_t kept = 0u;
    for (size_t i = 0u; i < list->count; ++i) {
        bool preset = false;
        for (size_t p = 0u; p < nk_adhoc_server_preset_count() && !preset; ++p) {
            const NkAdhocServerPreset *shipped = nk_adhoc_server_preset(p);
            preset = shipped && shipped->host && strcmp(shipped->host, list->entries[i].host) == 0;
        }
        if (!preset) list->entries[kept++] = list->entries[i];
    }
    list->count = kept;
}

static void player_online_play_load_shipped(PlayerApp *app, const char *why) {
    NkAdhocListStatus status = nk_adhoc_list_load_shipped(&app->online_play_list,
                                                          player_adhoc_list_app_log, app);
    player_adhoc_list_drop_presets(&app->online_play_list);
    app->online_play_list_live = false;
    /* The list's heading says it is the shipped copy; the status says only why. */
    snprintf(app->online_play_list_status, sizeof(app->online_play_list_status),
             status == NK_ADHOC_LIST_OK ? "%s"
                                        : "%s The list shipped with Nakagawa could not be read.",
             why);
}

static int SDLCALL player_adhoc_list_thread_main(void *userdata) {
    PlayerAdhocListJob *job = (PlayerAdhocListJob *)userdata;
    job->status = nk_adhoc_list_fetch(job->transport, NULL, true, &job->list,
                                      player_adhoc_list_job_log, job);
    if (player_worker_ends_alone(&job->done)) free(job);
    return 0;
}

/* The picker opened, or Refresh: the list is downloaded only with Online play on. */
static void player_online_play_list_start(PlayerApp *app, bool refresh) {
    PlayerAdhocListJob *job;
    if (nk_offline()) {
        player_online_play_load_shipped(app, NK_UI_STR(SHARED_OFFLINE_REASON));
        return;
    }
    if (!player_app_online_play_consented(&app->settings)) {
        player_online_play_load_shipped(app, "Turn Online play on to download PPSSPP's "
                                             "current list.");
        return;
    }
    if (!app->online_play_list_downloadable) {
        /* No transport: no thread, and no "Downloading" line for a download that cannot start. */
        player_online_play_load_shipped(app, nk_adhoc_list_status_text(NK_ADHOC_LIST_UNSUPPORTED));
        return;
    }
    /* Older cards could omit the host. Showing the new card is not a yes. */
    if (app->settings.online_play_consent_card < PLAYER_ONLINE_PLAY_CARD) {
        player_online_play_load_shipped(app, NK_UI_STR(SETTINGS_ONLINE_LIST_CONSENT));
        return;
    }
    if (s_adhoc_list_job != NULL || (app->online_play_list_live && !refresh)) return;
    if (!app->online_play_list_live && app->online_play_list.count == 0u) {
        player_online_play_load_shipped(app, "");
    }
    job = (PlayerAdhocListJob *)calloc(1, sizeof(*job));
    if (job) {
        job->transport = player_ui_test_adhoc_list_transport();
        job->thread = SDL_CreateThread(player_adhoc_list_thread_main, "nakagawa-adhoc-list", job);
    }
    if (!job || !job->thread) {
        free(job);
        snprintf(app->online_play_list_status, sizeof(app->online_play_list_status),
                 "Couldn't start the download.");
        return;
    }
    s_adhoc_list_job = job;
    app->online_play_list_busy = true;
    snprintf(app->online_play_list_status, sizeof(app->online_play_list_status),
             "Downloading PPSSPP's list from %s.", NK_ADHOC_LIST_HOST);
    player_dev_log_add(app, "online play", "downloading the server list from %s",
                       NK_ADHOC_LIST_URL);
}

static void player_online_play_list_poll(PlayerApp *app) {
    PlayerAdhocListJob *job = s_adhoc_list_job;
    char *line;
    if (!job || !SDL_GetAtomicInt(&job->done)) return;
    SDL_WaitThread(job->thread, NULL);
    s_adhoc_list_job = NULL;
    app->online_play_list_busy = false;
    line = job->log;
    while (line && *line) {
        char *end = strchr(line, '\n');
        if (end) *end = '\0';
        if (*line) player_dev_log_add(app, "online play", "%s", line);
        line = end ? end + 1 : NULL;
    }
    if (nk_offline()) {
        player_online_play_load_shipped(app, NK_UI_STR(SHARED_OFFLINE_REASON));
    } else if (!player_app_online_play_consented(&app->settings)) {
        /* Turned off while it downloaded: what came is not used. */
        player_online_play_load_shipped(app, "Turn Online play on to download PPSSPP's "
                                             "current list.");
    } else if (job->status == NK_ADHOC_LIST_OK) {
        app->online_play_list = job->list;
        player_adhoc_list_drop_presets(&app->online_play_list);
        app->online_play_list_live = true;
        snprintf(app->online_play_list_status, sizeof(app->online_play_list_status),
                 "Downloaded now from %s.", NK_ADHOC_LIST_HOST);
    } else {
        snprintf(app->online_play_list_status, sizeof(app->online_play_list_status),
                 "%s", nk_adhoc_list_status_text(job->status));
    }
    free(job);
}

/* Closing the player never waits on the download. */
static void player_online_play_list_shutdown(void) {
    if (!s_adhoc_list_job) return;
    if (!player_worker_left(s_adhoc_list_job->thread, &s_adhoc_list_job->done)) free(s_adhoc_list_job);
    s_adhoc_list_job = NULL;
}

/* How many people are playing (#5842). While the library or a game's page is open and Online play's
   card said so, a worker asks the selected server when it is due (NkAdhocCountBoard).
   Turning Online play off or starting a game ends the request on its way and drops what came. That
   is no failure of the server, which keeps its usual wait and its last count. The worker shares
   its job, as About news' does; closing the player waits a second for it at most. */
typedef struct {
    SDL_AtomicInt refs;
    SDL_AtomicInt stop;         /* Online play went off, a game starts, or the player closes */
    SDL_AtomicInt done;         /* result and report are the worker's until this is set */
    PackageHttpOpen transport;  /* NULL: the native one */
    PackageHttpCancel *cancel;
    const NkAdhocStatusSource *source;
    uint64_t started_ms;
    NkAdhocStatusResult result;
    NkAdhocStatusReport report;
} PlayerCountJob;

static NkAdhocCountBoard s_count_board;
static PlayerCountJob *s_count_job;

static void player_counts_release(PlayerCountJob *job) {
    if (!SDL_AtomicDecRef(&job->refs)) return;
    package_http_cancel_destroy(job->cancel);
    free(job);
}

static bool player_counts_keep_going(void *context) {
    PlayerCountJob *job = (PlayerCountJob *)context;
    return !SDL_GetAtomicInt(&job->stop) &&
           SDL_GetTicks() - job->started_ms < NK_ADHOC_STATUS_TIMEOUT_MS;
}

static int SDLCALL player_counts_thread(void *context) {
    PlayerCountJob *job = (PlayerCountJob *)context;
    job->result = nk_adhoc_status_fetch(job->transport, NULL, job->cancel,
                                        !SDL_GetAtomicInt(&job->stop), job->source,
                                        player_counts_keep_going, job, &job->report);
    SDL_SetAtomicInt(&job->done, 1);
    player_counts_release(job);
    return 0;
}

static void player_counts_stop(void) {
    if (!s_count_job) return;
    SDL_SetAtomicInt(&s_count_job->stop, 1);
    package_http_cancel(s_count_job->cancel);
}

/* A game that starts or runs has the connection to itself. */
static bool player_counts_game(const PlayerApp *app) {
    return app->launch_pending || app->is_game_running;
}

/* Each pass: takes the answer that came, and ends a request that is too slow or no longer wanted. */
static void player_counts_poll(PlayerApp *app) {
    PlayerCountJob *job = s_count_job;
    if (!player_app_online_counts_allowed(app) && app->online_counts) {
        player_counts_stop();
        nk_adhoc_counts_clear(&s_count_board);
        app->online_counts = NULL;
    }
    if (!job) return;
    if (!SDL_GetAtomicInt(&job->done)) {
        if (player_counts_game(app)) player_counts_stop();
        else if (!player_counts_keep_going(job)) package_http_cancel(job->cancel);
        return;
    }
    if (!SDL_GetAtomicInt(&job->stop)) {
        const bool ok = job->result == NK_ADHOC_STATUS_OK;
        if (!ok) {
            player_dev_log_add(app, "online play", "player count from %s: %s", job->source->host,
                               nk_adhoc_status_result_name(job->result));
        }
        nk_adhoc_counts_answer(&s_count_board, job->source, ok ? &job->report : NULL,
                               SDL_GetTicks());
    }
    s_count_job = NULL;
    player_counts_release(job);
}

/* The library or a game's page is on screen. */
static void player_counts_page(PlayerApp *app) {
    const NkAdhocStatusSource *source;
    PlayerCountJob *job;
    SDL_Thread *thread = NULL;
    const uint64_t now = SDL_GetTicks();
    if (!player_app_online_counts_allowed(app)) return;
    nk_adhoc_counts_select(&s_count_board, app->settings.online_play_server, now);
    app->online_counts = &s_count_board;
    if (s_count_job || player_counts_game(app)) return; /* one worker at a time */
    source = nk_adhoc_counts_ask(&s_count_board, now);
    if (!source) return;
    job = (PlayerCountJob *)calloc(1u, sizeof(*job));
    if (job) {
        job->transport = player_ui_test_adhoc_status_transport();
        job->cancel = package_http_cancel_create();
        job->source = source;
        job->started_ms = now;
        SDL_SetAtomicInt(&job->refs, 2);
        thread = SDL_CreateThread(player_counts_thread, "nakagawa-counts", job);
        if (!thread) {
            SDL_SetAtomicInt(&job->refs, 1);
            player_counts_release(job);
        }
    }
    if (!thread) {
        player_dev_log_add(app, "online play", "player count: couldn't start the request");
        return;
    }
    SDL_DetachThread(thread);
    s_count_job = job;
}

static void player_counts_shutdown(PlayerApp *app) {
    player_counts_stop();
    /* The request ends within a moment. A worker still inside the TLS library while the process
       exits can crash it (seen on Linux), so it gets up to a second. */
    for (int i = 0; s_count_job && i < 100 && !SDL_GetAtomicInt(&s_count_job->done); i++)
        SDL_Delay(10u);
    if (s_count_job) player_counts_release(s_count_job);
    s_count_job = NULL;
    app->online_counts = NULL;
}

/* Check online features (#4759): CHECK NOW on its page. One worker per feature that is on, each
   with its own time limit, sends one small request of the kind the feature sends itself, to the
   host it already uses, and drops the answer: nothing is written and no setting changes. A
   feature that is off gets no worker. As with the news, the worker and the frame each hold a
   reference, so CANCEL, leaving the page, the time limit and closing the player never wait for
   one: its request is cancelled, and it frees itself when it ends. */
#define PLAYER_ONLINE_CHECK_LIMIT_MS 20000u
/* The one cover the check asks for: a disc of the bundled Redump list, so that the request says
   nothing about the user's games. */
#define PLAYER_ONLINE_CHECK_COVER "Patapon (USA)"
#define PLAYER_ONLINE_CHECK_BODY_MAX 4096u
_Static_assert(PLAYER_UI_ONLINE_CHECK_LINES == PLAYER_ONLINE_CHECK_COUNT,
               "the page has one line per feature (player_ui_nk.c)");

typedef struct {
    SDL_AtomicInt refs;
    SDL_AtomicInt done;
    SDL_AtomicInt cancelled;
    PackageHttpCancel *cancel;
    PackageHttpOpen transport;           /* the features that download with a GET */
    PlayerOnlineCheckFeature feature;
    uint32_t limit_ms;
    uint64_t deadline_ms;                /* SDL_GetTicks */
    char host[NK_ADHOC_SERVER_MAX_LEN + 1u];
    uint16_t lobby_port;
    uint16_t data_port;
    char user_agent[NK_ACH_USER_AGENT_MAX];
    bool unopened;                       /* the worker's: a request got no answer; line says why */
    PlayerOnlineCheckLine line;          /* the worker's result, read after done */
} PlayerOnlineCheckJob;

static PlayerOnlineCheckJob *s_online_check_jobs[PLAYER_ONLINE_CHECK_COUNT];

static void player_online_check_release(PlayerOnlineCheckJob *job) {
    if (SDL_AtomicDecRef(&job->refs)) {
        package_http_cancel_destroy(job->cancel);
        free(job);
    }
}

static bool player_online_check_cancelled(void *context) {
    return SDL_GetAtomicInt(&((PlayerOnlineCheckJob *)context)->cancelled) != 0;
}

static void player_online_check_result(PlayerOnlineCheckJob *job, PlayerOnlineCheckState state,
                                       const char *detail) {
    job->line.state = state;
    snprintf(job->line.detail, sizeof(job->line.detail), "%s", detail ? detail : "");
}

/* A request the transport did not answer: refused before it was sent, answered with an HTTP
   error, or no answer. */
static void player_online_check_unopened(PlayerOnlineCheckJob *job,
                                         const PackageHttpResponse *response) {
    char code[32];
    if (response->refused && strcmp(response->refused, PACKAGE_HTTP_REFUSED_NO_CLIENT) == 0) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_NO_CLIENT, NULL);
    } else if (response->refused &&
               strcmp(response->refused, PACKAGE_HTTP_REFUSED_LOCAL_CURL) == 0) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_LOCAL_CURL, NULL);
    } else if (response->http_status != 0) {
        snprintf(code, sizeof(code), "HTTP_%d", response->http_status);
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, code);
    } else {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_NOT_REACHED, "NOT_REACHED");
    }
}

/* The transport each GET of the check goes through: the feature's own, with why a request got no
   answer kept as the job's result, since the readers above it (cheat_db.h, news.h) name every
   such failure the same. */
typedef struct {
    PackageHttpOptions options;
    PlayerOnlineCheckJob *job;
} PlayerOnlineCheckGet;

static bool player_online_check_get(void *context, const char *url, const char *allowed_hosts,
                                    PackageHttpResponse *response) {
    PlayerOnlineCheckGet *get = context;
    get->job->unopened = !get->job->transport(&get->options, url, allowed_hosts, response);
    if (get->job->unopened) player_online_check_unopened(get->job, response);
    return !get->job->unopened;
}

/* Opens url, which must be answered with 200 from host, and reads its first bytes into head;
   the rest is never asked for. False with the job's result set. announced is the file's size
   when the answer gives one, else 0. */
static bool player_online_check_head(PlayerOnlineCheckJob *job, const char *user_agent,
                                     const char *url, const char *host, unsigned char *head,
                                     size_t wanted, uint64_t *announced) {
    PlayerOnlineCheckGet get = {{user_agent, job->cancel}, job};
    PackageHttpResponse response;
    size_t used = 0u;
    char code[32];
    memset(&response, 0, sizeof(response));
    if (!player_online_check_get(&get, url, host, &response)) return false;
    if (!response.final_url || !package_builder_url_allowed(response.final_url, host)) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "OTHER_HOST");
    } else if (response.http_status != 0 && response.http_status != 200) {
        snprintf(code, sizeof(code), "HTTP_%d", response.http_status);
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, code);
    } else if (job->feature == PLAYER_ONLINE_CHECK_COVER_ART
                   ? !package_http_type_matches(&response, "image/png")
                   : !package_http_type_matches(&response, "text/plain") &&
                     !package_http_type_matches(&response, "application/octet-stream")) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "UNREADABLE");
    } else {
        bool reading = response.read != NULL;
        while (reading && used < wanted && !player_online_check_cancelled(job)) {
            size_t got = 0u;
            reading = response.read(response.context, head + used, wanted - used, &got);
            if (got == 0u) break;
            used += got;
        }
        if (used < wanted) {
            player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "CUT_SHORT");
        }
        *announced = response.has_content_length ? response.content_length : 0u;
    }
    if (response.close) response.close(response.context);
    return used == wanted;
}

static void player_online_check_cover(PlayerOnlineCheckJob *job) {
    unsigned char head[33];              /* the PNG signature and its IHDR chunk */
    char url[NK_COVER_ART_URL_MAX];
    uint64_t announced = 0u;
    if (!nk_cover_art_boxart_url(PLAYER_ONLINE_CHECK_COVER, url, sizeof(url)) ||
        !player_online_check_head(job, NK_COVER_ART_USER_AGENT, url, NK_COVER_ART_HOST, head,
                                  sizeof(head), &announced)) return;
    if (announced > NK_COVER_ART_MAX_BYTES) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "TOO_LARGE");
    } else if (!nk_cover_art_validate_png_header(head, sizeof(head), NK_COVER_ART_MAX_SIDE, NULL,
                                                 NULL)) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "NOT_A_PICTURE");
    } else {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_OK, NULL);
    }
}

/* The page's own two requests: the list of sources, then the start of the file it names first. */
static void player_online_check_cheat_db(PlayerOnlineCheckJob *job) {
    PlayerOnlineCheckGet get = {{NK_CHEAT_DB_USER_AGENT, job->cancel}, job};
    NkCheatDbSources sources;
    unsigned char head[64];
    uint64_t announced = 0u;
    const NkCheatDbStatus status = nk_cheat_db_fetch_sources(player_online_check_get, &get,
                                                             &sources, NULL, 0u);
    if (job->unopened) return;
    if (status != NK_CHEAT_DB_OK) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER,
                                   nk_cheat_db_status_name(status));
        return;
    }
    const NkCheatDbSource *source = &sources.sources[0];
    const size_t wanted = source->size < sizeof(head) ? (size_t)source->size : sizeof(head);
    if (player_online_check_cancelled(job) ||
        !player_online_check_head(job, NK_CHEAT_DB_USER_AGENT, source->url, NK_CHEAT_DB_HOST, head,
                                  wanted, &announced)) return;
    if (announced != 0u && announced != source->size) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER,
                                   nk_cheat_db_status_name(NK_CHEAT_DB_SIZE_MISMATCH));
    } else {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_OK, NULL);
    }
}

static void player_online_check_achievements(PlayerOnlineCheckJob *job) {
    PackageHttpOptions options = {job->user_agent, job->cancel};
    PackageHttpResponse response;
    PlayerUiTestHttpRequest send = player_ui_test_achievements_transport();
    char url[256];
    char post[96];
    char type[64];
    unsigned char body[PLAYER_ONLINE_CHECK_BODY_MAX];
    size_t used = 0u;
    char code[32];
    if (!send) send = package_builder_native_transport_request;
    if (!nk_ach_check_request(url, sizeof(url), post, sizeof(post), type, sizeof(type))) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_NOT_STARTED, NULL);
        return;
    }
    memset(&response, 0, sizeof(response));
    if (!send(&options, url, NK_ACH_HOST, "POST", type, post, strlen(post), &response)) {
        player_online_check_unopened(job, &response);
        return;
    }
    if (!response.final_url || !nk_ach_url_allowed(response.final_url)) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "OTHER_HOST");
    } else if (!package_http_type_matches(&response, "application/json")) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER, "UNREADABLE");
    } else {
        bool whole = false;
        while (response.read && used < sizeof(body)) {
            size_t got = 0u;
            if (!response.read(response.context, body + used, sizeof(body) - used, &got)) break;
            if (got == 0u) {
                whole = !response.has_content_length || response.content_length == used;
                break;
            }
            used += got;
        }
        snprintf(code, sizeof(code), "HTTP_%d", response.http_status);
        if (whole && nk_ach_check_answer_ok((const char *)body, used, response.http_status)) {
            player_online_check_result(job, PLAYER_ONLINE_CHECK_OK, NULL);
        } else {
            player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER,
                                       response.http_status != 200 ? code
                                       : whole ? "UNREADABLE" : "CUT_SHORT_OR_TOO_LARGE");
        }
    }
    if (response.close) response.close(response.context);
}

static void player_online_check_news(PlayerOnlineCheckJob *job) {
    PlayerOnlineCheckGet get = {{NK_NEWS_USER_AGENT, job->cancel}, job};
    NkNewsFeed feed;
    const NkNewsStatus status = nk_news_fetch(player_online_check_get, &get, &feed, NULL, 0);
    if (job->unopened) return;
    player_online_check_result(job, status == NK_NEWS_OK ? PLAYER_ONLINE_CHECK_OK
                                                         : PLAYER_ONLINE_CHECK_BAD_ANSWER,
                               status == NK_NEWS_OK ? NULL : nk_news_status_name(status));
}

/* The check itself: its answer is read as Settings > Updates reads it, and dropped. */
static void player_online_check_updates(PlayerOnlineCheckJob *job) {
    PlayerOnlineCheckGet get = {{NK_UPDATE_USER_AGENT, job->cancel}, job};
    NkUpdateCheckResult found;
    NkUpdateError error;
    if (nk_update_check(NULL, player_online_check_get, &get, NK_PLAYER_VERSION, &found, &error) ||
        strcmp(error.code, "UPDATE_NO_RELEASES") == 0) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_OK, NULL);
    } else if (!job->unopened) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_BAD_ANSWER,
                                   strcmp(error.code, "UPDATE_OFFLINE") == 0 ? "CUT_SHORT"
                                                                             : error.code);
    }
}

/* Connects to the server the Online play card named and closes again; it never logs in, so no
   name, console ID or game is sent (nk_relay_probe). */
static void player_online_check_relay(PlayerOnlineCheckJob *job) {
    const NkAdhocRelayConfig server = {job->host, job->lobby_port, job->data_port, 0u};
    if (!player_ui_test_relay_check_allowed(job->host, job->lobby_port)) {
        player_online_check_result(job, PLAYER_ONLINE_CHECK_NOT_REACHED, "NOT_REACHED");
        return;
    }
    const NkRelayProbe result = nk_relay_probe(&server, job->limit_ms,
                                               player_online_check_cancelled, job);
    player_online_check_result(job, result == NK_RELAY_PROBE_OK ? PLAYER_ONLINE_CHECK_OK
                                    : result == NK_RELAY_PROBE_TIMED_OUT
                                        ? PLAYER_ONLINE_CHECK_TIMED_OUT
                                    : result == NK_RELAY_PROBE_CANCELLED
                                        ? PLAYER_ONLINE_CHECK_CANCELLED
                                        : PLAYER_ONLINE_CHECK_NOT_REACHED,
                               result == NK_RELAY_PROBE_OK ? NULL : nk_relay_probe_name(result));
}

static int SDLCALL player_online_check_thread(void *context) {
    PlayerOnlineCheckJob *job = context;
    switch (job->feature) {
        case PLAYER_ONLINE_CHECK_ONLINE_PLAY: player_online_check_relay(job); break;
        case PLAYER_ONLINE_CHECK_COVER_ART: player_online_check_cover(job); break;
        case PLAYER_ONLINE_CHECK_CHEAT_DB: player_online_check_cheat_db(job); break;
        case PLAYER_ONLINE_CHECK_ACHIEVEMENTS: player_online_check_achievements(job); break;
        case PLAYER_ONLINE_CHECK_NEWS: player_online_check_news(job); break;
        case PLAYER_ONLINE_CHECK_UPDATES: player_online_check_updates(job); break;
        case PLAYER_ONLINE_CHECK_COUNT: break;
    }
    SDL_SetAtomicInt(&job->done, 1);
    player_online_check_release(job);
    return 0;
}

/* Whether RetroAchievements has a stored sign-in. The token is read only to be wiped. */
static bool player_online_check_signed_in(void) {
    char username[256] = "";
    char token[1024] = "";
    const bool stored = player_ach_credential_read(username, sizeof username, token, sizeof token);
    nk_secure_zero(token, sizeof token);
    nk_secure_zero(username, sizeof username);
    return stored;
}

/* What the feature needs before its worker may start. READY starts it; any other state is the
   line's, and nothing is sent. */
static PlayerOnlineCheckState player_online_check_prepare(const PlayerApp *app,
                                                          PlayerOnlineCheckJob *job) {
    if (!player_app_online_check_on(app, job->feature))
        return player_app_online_check_off(app, job->feature);
    switch (job->feature) {
        case PLAYER_ONLINE_CHECK_ONLINE_PLAY:
            return nk_adhoc_relay_parse_server(app->settings.online_play_server, job->host,
                                               sizeof(job->host), &job->lobby_port,
                                               &job->data_port)
                       ? PLAYER_ONLINE_CHECK_READY : PLAYER_ONLINE_CHECK_NOT_REACHED;
        case PLAYER_ONLINE_CHECK_ACHIEVEMENTS: {
            char system[NK_ACH_USER_AGENT_SYSTEM_MAX];
            if (!app->achievements_store_available) return PLAYER_ONLINE_CHECK_UNAVAILABLE;
            if (!player_online_check_signed_in()) return PLAYER_ONLINE_CHECK_NOT_SIGNED_IN;
            if (!nk_platform_os_description(system, sizeof system)) system[0] = '\0';
            return nk_ach_user_agent(NK_PLAYER_VERSION, system, job->user_agent,
                                     sizeof job->user_agent)
                       ? PLAYER_ONLINE_CHECK_READY : PLAYER_ONLINE_CHECK_NOT_STARTED;
        }
        case PLAYER_ONLINE_CHECK_COVER_ART:
            job->transport = player_ui_test_cover_art_transport();
            if (!job->transport) job->transport = package_builder_native_transport();
            break;
        case PLAYER_ONLINE_CHECK_CHEAT_DB:
            job->transport = player_ui_test_cheat_db_transport();
            if (!job->transport && package_builder_native_transport()) {
                job->transport = player_cheat_db_native_get;
            }
            break;
        case PLAYER_ONLINE_CHECK_NEWS:
            if (!app->news_available) return PLAYER_ONLINE_CHECK_UNAVAILABLE;
            job->transport = player_ui_test_news_transport();
            if (!job->transport) job->transport = player_news_native_get;
            break;
        case PLAYER_ONLINE_CHECK_UPDATES:
            job->transport = player_ui_test_update_transport();
            if (!job->transport) job->transport = package_builder_native_transport();
            break;
        case PLAYER_ONLINE_CHECK_COUNT: break;
    }
    return job->transport ? PLAYER_ONLINE_CHECK_READY : PLAYER_ONLINE_CHECK_UNAVAILABLE;
}

static void player_online_check_start(PlayerApp *app) {
    if (nk_offline()) return;   /* the page says so (#4959) */
    const uint32_t limit = player_ui_test_online_check_limit_ms(PLAYER_ONLINE_CHECK_LIMIT_MS);
    if (app->online_check.running) return;
    player_app_online_check_reset(app);
    for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) {
        PlayerOnlineCheckLine *line = &app->online_check.lines[i];
        SDL_Thread *thread = NULL;
        PlayerOnlineCheckJob *job = calloc(1, sizeof(*job));
        line->state = PLAYER_ONLINE_CHECK_NOT_STARTED;
        if (!job) continue;
        job->feature = (PlayerOnlineCheckFeature)i;
        job->limit_ms = limit;
        const PlayerOnlineCheckState ready = player_online_check_prepare(app, job);
        if (ready == PLAYER_ONLINE_CHECK_READY &&
            (job->cancel = package_http_cancel_create()) != NULL) {
            SDL_SetAtomicInt(&job->refs, 2);
            job->deadline_ms = SDL_GetTicks() + limit;
            thread = SDL_CreateThread(player_online_check_thread, "nakagawa-online-check", job);
        }
        if (!thread) {
            if (ready != PLAYER_ONLINE_CHECK_READY) line->state = ready;
            package_http_cancel_destroy(job->cancel);
            free(job);
            continue;
        }
        SDL_DetachThread(thread);
        s_online_check_jobs[i] = job;
        line->state = PLAYER_ONLINE_CHECK_RUNNING;
        app->online_check.running = true;
    }
}

/* Ends one worker's part in the page: its request is cancelled and its result never read. */
static void player_online_check_drop(int index) {
    PlayerOnlineCheckJob *job = s_online_check_jobs[index];
    if (!job) return;
    s_online_check_jobs[index] = NULL;
    SDL_SetAtomicInt(&job->cancelled, 1);
    package_http_cancel(job->cancel);
    player_online_check_release(job);
}

/* The frame's half: a press, each result as it comes, and the time limit. Leaving the page, by
   whatever way, cancels what is still running. */
static void player_online_check_tick(PlayerApp *app) {
    const bool cancel = app->online_check.cancel_requested ||
                        app->active_view != VIEW_ONLINE_CHECK;
    if (app->online_check.start_requested && !cancel) player_online_check_start(app);
    app->online_check.start_requested = false;
    app->online_check.cancel_requested = false;
    if (!app->online_check.running) return;
    app->online_check.running = false;
    for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) {
        PlayerOnlineCheckJob *job = s_online_check_jobs[i];
        PlayerOnlineCheckLine *line = &app->online_check.lines[i];
        if (!job) continue;
        if (SDL_GetAtomicInt(&job->done) != 0) {
            *line = job->line;
        } else if (cancel) {
            line->state = PLAYER_ONLINE_CHECK_CANCELLED;
        } else if (SDL_GetTicks() >= job->deadline_ms) {
            line->state = PLAYER_ONLINE_CHECK_TIMED_OUT;
        } else {
            app->online_check.running = true;
            continue;
        }
        player_online_check_drop(i);
        player_dev_log_add(app, "online check", "%s: %s%s%s",
                           player_online_check_name((PlayerOnlineCheckFeature)i),
                           player_online_check_text((PlayerOnlineCheckFeature)i, line->state),
                           line->detail[0] ? " " : "", line->detail);
    }
}

/* Closing the player never waits for a check. */
static void player_online_check_shutdown(void) {
    for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) player_online_check_drop(i);
}

/* The picker's row: the shipped servers, then the list's. */
static const char *player_online_play_row_host(const PlayerApp *app, int row) {
    size_t presets = nk_adhoc_server_preset_count();
    if (row < 0) return NULL;
    if ((size_t)row < presets) {
        const NkAdhocServerPreset *preset = nk_adhoc_server_preset((size_t)row);
        return preset ? preset->host : NULL;
    }
    if ((size_t)row - presets < app->online_play_list.count) {
        return app->online_play_list.entries[(size_t)row - presets].host;
    }
    return NULL;
}

/* The console ID, as the runtime keeps it in the data folder's registry/system.json. */
static NkConsoleIdStatus player_console_id_path(char *out, size_t out_size) {
    char root[NK_MAX_PATH];
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !nk_adhoc_console_registry_path(root, out, out_size)) {
        return NK_CONSOLE_ID_UNREADABLE;
    }
    return NK_CONSOLE_ID_OK;
}

static void player_online_play_read_console_id(PlayerApp *app) {
    char path[NK_MAX_PATH];
    char hex[NK_CONSOLE_ID_HEX_LEN + 1u];
    NkConsoleIdStatus status = player_console_id_path(path, sizeof(path));
    if (status == NK_CONSOLE_ID_OK) status = nk_adhoc_console_id_read(path, hex);
    app->online_play_console_id_ok =
        status == NK_CONSOLE_ID_OK &&
        nk_adhoc_console_id_display(hex, app->online_play_console_id,
                                    sizeof(app->online_play_console_id));
    if (!app->online_play_console_id_ok) {
        app->online_play_console_id[0] = '\0';
        if (status != NK_CONSOLE_ID_NONE) {
            snprintf(app->online_play_console_note, sizeof(app->online_play_console_note), "%s",
                     nk_adhoc_console_id_status_text(status));
        }
    }
}

static void player_online_play_new_console_id(PlayerApp *app) {
    char path[NK_MAX_PATH];
    char hex[NK_CONSOLE_ID_HEX_LEN + 1u];
    NkConsoleIdStatus status;
    if (app->is_game_running) {
        snprintf(app->online_play_console_note, sizeof(app->online_play_console_note), "%s",
                 "Close the game first: a running game keeps the console ID it started with.");
        player_dev_log_add(app, "online play", "New console ID refused: a game is running");
        return;
    }
    status = player_console_id_path(path, sizeof(path));
    if (status == NK_CONSOLE_ID_OK) status = nk_adhoc_console_id_renew(path, hex);
    if (status == NK_CONSOLE_ID_OK) {
        snprintf(app->online_play_console_note, sizeof(app->online_play_console_note), "%s",
                 "New console ID made. Games use it from the next one you start.");
    } else {
        snprintf(app->online_play_console_note, sizeof(app->online_play_console_note), "%s",
                 nk_adhoc_console_id_status_text(status));
    }
    player_dev_log_add(app, "online play", "New console ID: %s",
                       nk_adhoc_console_id_status_text(status));
    player_online_play_read_console_id(app);
}

static void player_online_play_open_page(PlayerApp *app) {
    app->online_play_notice[0] = '\0';
    app->online_play_console_note[0] = '\0';
    player_online_play_read_console_id(app);
    if (player_app_online_play_ask_again(app)) return; /* the card says something new */
    player_app_set_view(app, VIEW_ONLINE_PLAY_SETTINGS);
}

static void player_online_play_open_servers(PlayerApp *app) {
    app->online_play_card_server[0] = '\0';
    player_app_set_view(app, VIEW_ONLINE_PLAY_SERVERS);
    player_online_play_list_start(app, false);
}

static void player_update_open_release_page(PlayerApp *app) {
    const char *url = app->update.check.newest.page_url;
    if (player_update_release_refused(&app->update)) return;   /* the page offers no such button */
    /* Only this repository's release pages, as the check verified. */
    if (!nk_update_is_release_page(url)) {
        return;
    }
    player_open_link(app, "The release page", url);
}

/* ---- Problem report (#1849) -----------------------------------------------------------
   `python tools/nk_cli.py report --json` does the work: it redacts, leaves out game data
   and writes a ZIP on this device. The preview (no ZIP, no toolchain check) runs when the page
   opens; Create runs the toolchain check, up to 90 s, so both run on a worker thread. */

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    bool create;
    bool skip_doctor;
    bool own_tools;          /* false: this release's own Python is not there, and no other may run */
    char install_root[NK_MAX_PATH];
    char data_root[NK_MAX_PATH];
    char logs_dir[NK_MAX_PATH];
    char config_dir[NK_MAX_PATH];
    char output_path[NK_MAX_PATH];
    PlayerReportGame game;
    /* The name travels as one "--title-name=<name>" argument: argparse would read a
       separate value that starts with '-' (a homebrew title) as an option. */
    char title_name_arg[sizeof("--title-name=") + NK_MAX_TITLE_LEN];
    PlayerReportState result;
} PlayerReportJob;

static PlayerReportJob *s_report_job;

static void player_report_command(const char *title_id, char *out, size_t size) {
    if (title_id[0] != '\0') {
        snprintf(out, size, "python tools/nk_cli.py report --title %s", title_id);
    } else {
        snprintf(out, size, "python tools/nk_cli.py report");
    }
}

/* Reads the --json answer. The child's stderr shares the file, so parsing starts
   at the first '{'. */
static bool player_report_read_answer(const char *path, PlayerReportState *out) {
    FILE *file = nk_fopen_utf8(path, "rb");
    char *text;
    char *start;
    long size;
    NkJsonNode *root;
    NkJsonNode *files;
    NkJsonNode *written;
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) <= 0 || size > (1 << 20) ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    text = (char *)calloc((size_t)size + 1u, 1u);
    if (!text) {
        fclose(file);
        return false;
    }
    if (fread(text, 1u, (size_t)size, file) != (size_t)size) {
        free(text);
        fclose(file);
        return false;
    }
    fclose(file);
    start = strchr(text, '{');
    root = start ? nk_json_parse(start, strlen(start), NULL, 0u) : NULL;
    free(text);
    if (!root) return false;
    written = nk_json_obj_get(root, "path");
    if (written && nk_json_is_string(written)) {
        snprintf(out->path, sizeof(out->path), "%s", nk_json_get_string(written));
    }
    files = nk_json_obj_get(root, "files");
    if (files && nk_json_is_array(files)) {
        size_t count = nk_json_array_count(files);
        /* The page lists the first PLAYER_REPORT_MAX_FILES; file_total counts every
           file, so its "and N more" counts what the ZIP really holds. */
        for (size_t i = 0u; i < count; ++i) {
            NkJsonNode *item = nk_json_array_get(files, i);
            NkJsonNode *name = item ? nk_json_obj_get(item, "name") : NULL;
            NkJsonNode *bytes = item ? nk_json_obj_get(item, "bytes") : NULL;
            double value = 0.0;
            if (!name || !nk_json_is_string(name)) continue;
            ++out->file_total;
            if (out->file_count >= PLAYER_REPORT_MAX_FILES) continue;
            snprintf(out->file_names[out->file_count], PLAYER_REPORT_FILE_NAME, "%s",
                     nk_json_get_string(name));
            if (bytes && nk_json_get_number(bytes, &value) && value > 0.0) {
                out->file_bytes[out->file_count] = (unsigned long long)value;
            }
            ++out->file_count;
        }
    }
    nk_json_free(root);
    return out->file_count > 0;
}

/* The tool's own refusal ("Report error: ..."), when it printed one. It comes last: the answer
   with the list of files can stand before it. */
static void player_report_error_line(const char *path, char *out, size_t size) {
    static const char prefix[] = "Report error: ";
    char text[1024];
    char *line;
    FILE *file = nk_fopen_utf8(path, "rb");
    size_t used;
    if (size > 0u) out[0] = '\0';
    if (!file) return;
    if (fseek(file, -(long)(sizeof(text) - 1u), SEEK_END) != 0) rewind(file);   /* a shorter file */
    used = fread(text, 1u, sizeof(text) - 1u, file);
    fclose(file);
    text[used] = '\0';
    line = strstr(text, prefix);
    if (!line) return;
    line[strcspn(line, "\r\n")] = '\0';
    snprintf(out, size, "%s", line + strlen(prefix));
}

static int SDLCALL player_report_thread_main(void *userdata) {
    PlayerReportJob *job = (PlayerReportJob *)userdata;
    PlayerReportState *out = &job->result;
    char python_path[NK_MAX_PATH];
    char cli_path[NK_MAX_PATH];
    const char *argv[24];
    int argc = 0;
    NkProcessHandle process;
    int exit_code;
    memset(&process, 0, sizeof(process));
    player_report_command(job->game.disc_id, out->command, sizeof(out->command));
    if (!job->own_tools ||
        !package_builder_find_python_in_root(job->install_root, job->data_root, python_path,
                                             sizeof(python_path))) {
        out->phase = PLAYER_REPORT_NO_PYTHON;
        goto finished;
    }
    if (!package_builder_find_cli(job->install_root, cli_path, sizeof(cli_path))) {
        out->phase = PLAYER_REPORT_FAILED;
        snprintf(out->message, sizeof(out->message),
                 "tools/nk_cli.py was not found next to the player, so the report can't be "
                 "made from here. Run the command from a Nakagawa Recomp source folder.");
        goto finished;
    }
    argv[argc++] = python_path;
    argv[argc++] = cli_path;
    argv[argc++] = "report";
    argv[argc++] = "--json";
    if (!job->create) argv[argc++] = "--preview";
    if (!job->create || job->skip_doctor) argv[argc++] = "--no-doctor";
    /* The commit the About page shows: an installed copy has no git folder for the report to ask (#4316). */
    if (NK_PLAYER_BUILD_COMMIT[0] != '\0') {
        argv[argc++] = "--build-commit";
        argv[argc++] = NK_PLAYER_BUILD_COMMIT;
    }
    if (job->game.disc_id[0] != '\0') {
        argv[argc++] = "--title";
        argv[argc++] = job->game.disc_id;
        if (job->game.title_name[0] != '\0') {
            (void)snprintf(job->title_name_arg, sizeof(job->title_name_arg), "--title-name=%s",
                           job->game.title_name);
            argv[argc++] = job->title_name_arg;
        }
    }
    argv[argc++] = "--user-data-root";
    argv[argc++] = job->data_root;
    argv[argc++] = "--logs-dir";
    argv[argc++] = job->logs_dir;
    argv[argc++] = "--config-dir";
    argv[argc++] = job->config_dir;
    argv[argc] = NULL;
    (void)nk_remove_utf8(job->output_path);   /* the spawn appends */
    if (!nk_platform_spawn_tool(python_path, argv, NULL, NULL, job->output_path, &process)) {
        out->phase = PLAYER_REPORT_FAILED;
        snprintf(out->message, sizeof(out->message), "Python could not be started.");
        goto finished;
    }
    exit_code = nk_platform_wait_process(&process, job->create ? 150000 : 60000);
    if (exit_code != 0) {
        nk_platform_terminate_process(&process);
    }
    nk_platform_close_process(&process);
    if (exit_code != 0 || !player_report_read_answer(job->output_path, out) ||
        (job->create && out->path[0] == '\0')) {
        char why[200];
        out->phase = player_report_failure_phase(exit_code);
        if (out->phase == PLAYER_REPORT_DISK_FULL) goto finished;
        player_report_error_line(job->output_path, why, sizeof(why));
        out->file_count = 0;
        out->file_total = 0;
        out->path[0] = '\0';
        snprintf(out->message, sizeof(out->message), "%s%sRun this in a terminal to see more: %s",
                 why, why[0] != '\0' ? " " : "", out->command);
        goto finished;
    }
    out->phase = job->create ? PLAYER_REPORT_DONE : PLAYER_REPORT_PREVIEWED;
finished:
    (void)nk_remove_utf8(job->output_path);
    if (player_worker_ends_alone(&job->done)) free(job);
    return 0;
}

static void player_report_start(PlayerApp *app, const PlayerReportGame *game, bool create) {
    PlayerReportJob *job;
    if (s_report_job != NULL) return;   /* one at a time */
    job = (PlayerReportJob *)calloc(1, sizeof(*job));
    if (!job) return;
    job->create = create;
    job->own_tools = player_app_report_root(app, job->install_root, sizeof(job->install_root));
    if (player_ui_test_report_data_root() != NULL) {
        job->skip_doctor = true;
        snprintf(job->data_root, sizeof(job->data_root), "%s", player_ui_test_report_data_root());
    } else if (app->runtime_root[0]) {
        snprintf(job->data_root, sizeof(job->data_root), "%s", app->runtime_root);
    } else if (!nk_platform_get_app_data_dir(job->data_root, sizeof(job->data_root))) {
        job->data_root[0] = '\0';
    }
    if (!nk_platform_get_path(NK_PATH_LOGS, job->logs_dir, sizeof(job->logs_dir))) {
        job->logs_dir[0] = '\0';
    }
    if (!nk_platform_get_path(NK_PATH_CONFIG, job->config_dir, sizeof(job->config_dir))) {
        job->config_dir[0] = '\0';
    }
    job->game = *game;
    if (job->data_root[0] == '\0' || job->logs_dir[0] == '\0' || job->config_dir[0] == '\0' ||
        snprintf(job->output_path, sizeof(job->output_path), "%s%creport-output.json",
                 job->data_root, nk_platform_path_separator()) >= (int)sizeof(job->output_path)) {
        memset(&app->report, 0, sizeof(app->report));
        app->report.game = job->game;
        player_report_command(job->game.disc_id, app->report.command, sizeof(app->report.command));
        app->report.phase = PLAYER_REPORT_FAILED;
        snprintf(app->report.message, sizeof(app->report.message),
                 "Nakagawa's folders are not available. Run this in a terminal: %s",
                 app->report.command);
        free(job);
        return;
    }
    job->thread = player_ui_test_fail_report_thread_create()
        ? NULL : SDL_CreateThread(player_report_thread_main, "nakagawa-report", job);
    if (!job->thread) {
        memset(&app->report, 0, sizeof(app->report));
        app->report.game = job->game;
        player_report_command(job->game.disc_id, app->report.command, sizeof(app->report.command));
        app->report.phase = PLAYER_REPORT_FAILED;
        snprintf(app->report.message, sizeof(app->report.message),
                 "The report could not be started. Run this in a terminal: %s",
                 app->report.command);
        free(job);
        return;
    }
    s_report_job = job;
    player_app_begin_problem_report(app, &job->game, create);
    player_report_command(job->game.disc_id, app->report.command, sizeof(app->report.command));
    player_dev_log_add(app, "report", "problem report %s started", create ? "create" : "preview");
}

static void player_report_poll(PlayerApp *app) {
    PlayerReportJob *job = s_report_job;
    if (!job || !SDL_GetAtomicInt(&job->done)) return;
    SDL_WaitThread(job->thread, NULL);
    s_report_job = NULL;
    PlayerReportGame next;
    const bool start_next = player_app_finish_problem_report(app, &job->result, job->create, &next);
    player_dev_log_add(app, "report", "problem report finished (state %d, %d files)",
                       (int)app->report.phase, app->report.file_count);
    free(job);
    if (start_next) player_report_start(app, &next, false);
}

static void player_report_show(PlayerApp *app) {
    player_app_set_view(app, VIEW_PROBLEM_REPORT);
    app->report.copied = false;
    if (player_ui_host_is_pc(player_ui_nk_host())) {
        PlayerReportGame game;
        if (player_app_open_problem_report(app, s_report_job != NULL, &game)) {
            player_report_start(app, &game, false);
        }
    }
}

/* Settings > Problem report. Only a PC has the Python tool that lists and writes the ZIP, and a
   ZIP that holds its Python packed unpacks it first (#4266): the page opens once that is done
   (player_unpack_poll). */
static void player_open_problem_report(PlayerApp *app) {
    if (s_report_job == NULL && player_app_unpack_for_report(app)) return;
    player_report_show(app);
}

/* Copy details on Android's Problem report page: the clipboard and nowhere else. */
static void player_ui_copy_log_report(PlayerApp *app) {
    static char report[PLAYER_ERROR_DETAILS_MAX + 4096 +
                       PLAYER_LOG_REPORT_LINES * (PLAYER_DEV_LOG_LINE_MAX + 3u)];
    (void)player_app_format_log_report(app, player_report_version(), report, sizeof(report));
    app->report.copied = report[0] && SDL_SetClipboardText(report);
    player_ui_test_report_copied_details(app->report.copied, report);
    if (!app->report.copied) {
        player_dev_log_add(app, "report", "Copy details: the clipboard did not take the report (%s)",
                           SDL_GetError());
    }
}

/* The third-party notices are the existing licences screen. Android has only the app's own: the
   list of downloaded build tools is a PC's, read with a tool of its own. */
static void player_open_notices(PlayerApp *app, bool from_about) {
    if (!player_ui_host_is_pc(player_ui_nk_host())) {
        player_app_close_license_document(app);
        player_app_set_view(app, VIEW_PREREQ_ABOUT);
        app->notices_from_about = from_about;
    } else if (from_about) {
        (void)player_app_open_notices_from_about(app);
    } else {
        (void)player_app_open_prerequisite_about(app);
    }
}

static void player_report_shutdown(void) {
    if (!s_report_job) return;
    if (!player_worker_left(s_report_job->thread, &s_report_job->done)) free(s_report_job);
    s_report_job = NULL;
}

/* Confirmation can re-read a whole stick. Only the worker touches its copy. */
static struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    PlayerMovePage page;
} s_move;

static int SDLCALL player_move_worker(void *unused) {
    (void)unused;
    if (!player_review_move(&s_move.page, PLAYER_MOVE_CONFIRM))
        fprintf(stderr, "[PLAYER] %s\n", s_move.page.summary);
    SDL_SetAtomicInt(&s_move.done, 1);
    return 0;
}

static void player_move_start(PlayerApp *app) {
    if (s_move.thread || !app->move.question) return;
    s_move.page = app->move;
    app->move = (PlayerMovePage){.open = true};
    const char *message = NK_UI_STR(REMOVE_SAVES_BRING_IN_BUSY);
    if (!app->launch_pending && !app->is_game_running && !player_app_removal_running(app)) {
        SDL_SetAtomicInt(&s_move.done, 0);
        s_move.thread = SDL_CreateThread(player_move_worker, "save-move", NULL);
        message = s_move.thread ? NK_UI_STR(SETTINGS_ONLINE_CHECK_WORKING)
                                : NK_UI_STR(SETTINGS_MOVE_FAILED);
    }
    snprintf(app->move.summary, sizeof(app->move.summary), "%s", message);
}

/* The Settings controls. Each change is saved as it is made. */
static void player_ui_settings_apply(PlayerApp *app, PlayerUiSettingsOp op, size_t arg,
                                     int choice_index) {
    switch (op) {
        case PLAYER_UI_SETTINGS_CHECK_UPDATES:
            player_app_set_view(app, VIEW_UPDATES);
            app->update.from_start = false;
            app->update.from_launch = false;
            if (app->update_check_available) player_update_start(app, PLAYER_UPDATE_JOB_CHECK);
            break;
        case PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT:
            player_open_problem_report(app);
            break;
        case PLAYER_UI_SETTINGS_COPY_REPORT: player_ui_copy_log_report(app); break;
        case PLAYER_UI_SETTINGS_NEXT_REPORT: {
            PlayerReportGame game;
            if (s_report_job == NULL && player_app_next_problem_report(app, &game)) {
                player_report_start(app, &game, false);
            }
            break;
        }
        case PLAYER_UI_SETTINGS_CREATE_REPORT:
            if (app->report.phase != PLAYER_REPORT_PREVIEWING &&
                app->report.phase != PLAYER_REPORT_CREATING) {
                player_report_start(app, &app->report.game, true);
            }
            break;
        case PLAYER_UI_SETTINGS_OPEN_REPORT_FOLDER: {
            char folder[NK_MAX_PATH];
            if (player_path_parent_folder(app->report.path, folder, sizeof(folder))) {
                (void)player_app_request_open_folder(app, folder);
            }
            break;
        }
        case PLAYER_UI_SETTINGS_OPEN_UPDATES:
            app->update.notice = false;
            player_app_set_view(app, VIEW_UPDATES);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_UPDATE_AT_START:
            player_app_toggle_update_check_at_start(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_DISCORD:
            player_app_toggle_discord_presence(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_COVER_ART:
            player_app_toggle_download_cover_art(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_CHEATS:
            player_app_toggle_cheats(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_CHEAT_DB:
            player_cheat_db_open(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_ONLINE_CHECK:
            player_cheat_db_refresh_installed(app);
            player_app_online_check_reset(app);
            player_app_set_view(app, VIEW_ONLINE_CHECK);
            break;
        case PLAYER_UI_SETTINGS_START_ONLINE_CHECK:
            if (app->active_view == VIEW_ONLINE_CHECK) app->online_check.start_requested = true;
            break;
        case PLAYER_UI_SETTINGS_CANCEL_ONLINE_CHECK:
            app->online_check.cancel_requested = true;
            break;
        case PLAYER_UI_SETTINGS_FETCH_CHEAT_DB_SOURCES:
            if (app->active_view == VIEW_CHEAT_DB && app->cheat_db.download_available) {
                player_cheat_db_start(app, PLAYER_CHEAT_DB_LIST);
            }
            break;
        case PLAYER_UI_SETTINGS_CHOOSE_CHEAT_DB_FILE:
            if (app->active_view == VIEW_CHEAT_DB && !app->cheat_db.busy) {
                app->cheat_db.picking = true;
                app->request_cheat_db_picker = true;
            }
            break;
        case PLAYER_UI_SETTINGS_CONFIRM_CHEAT_DB:
            if (app->active_view == VIEW_CHEAT_DB_CONFIRM) {
                player_cheat_db_start(app, app->cheat_db.import_path[0]
                    ? PLAYER_CHEAT_DB_IMPORT : PLAYER_CHEAT_DB_DOWNLOAD);
            }
            break;
        case PLAYER_UI_SETTINGS_IMPORT_DISC_LIST:
            if (app->active_view == VIEW_BUILD_CACHE) app->request_disc_list_picker = true;
            break;
        case PLAYER_UI_SETTINGS_RESET_DISC_LIST:
            if (app->active_view == VIEW_BUILD_CACHE) player_app_disc_list_change(app, NULL);
            break;
        case PLAYER_UI_SETTINGS_REFRESH_COVER_ART:
            /* Offline, the covers it deletes could not come back. */
            if (!nk_offline()) app->request_cover_art_refresh = true;
            break;
        case PLAYER_UI_SETTINGS_DOWNLOAD_UPDATE:
            if (player_update_download_chosen(&app->update, nk_platform_connection_may_charge() ||
                                              player_ui_test_connection_may_charge())) {
                player_update_start(app, PLAYER_UPDATE_JOB_DOWNLOAD);
            }
            break;
        case PLAYER_UI_SETTINGS_CANCEL_UPDATE:
            app->update.charge_question = false;
            if (s_update_job && s_update_job->kind == PLAYER_UPDATE_JOB_DOWNLOAD) {
                player_update_cancel(s_update_job);
            }
            break;
        case PLAYER_UI_SETTINGS_INSTALL_UPDATE:
            if (player_update_can_install(&app->update) && !player_update_install_blocker(app)) {
                player_update_start(app, PLAYER_UPDATE_JOB_INSTALL);
            }
            break;
        case PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER: {
            char folder[NK_MAX_PATH];
            if (app->update.phase == PLAYER_UPDATE_INSTALLED) {
                (void)player_app_request_open_folder(app, app->update.install_dir);
                break;
            }
            if (player_path_parent_folder(app->update.zip_path, folder, sizeof(folder))) {
                (void)player_app_request_open_folder(app, folder);
            }
            break;
        }
        case PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE: player_update_open_release_page(app); break;
        case PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER:
            (void)player_app_request_user_folder(app, NK_PATH_DATA);
            break;
        case PLAYER_UI_SETTINGS_OPEN_LOGS:
            (void)player_app_request_user_folder(app, NK_PATH_LOGS);
            break;
        case PLAYER_UI_SETTINGS_CYCLE_RESOLUTION: player_app_cycle_resolution_scale(app, 1); break;
        case PLAYER_UI_SETTINGS_TOGGLE_PACING:
            player_app_set_fps_cap(app, app->settings.fps_cap < 0 ? 0 : -1);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_VSYNC: player_app_toggle_vsync(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_PAUSE_IN_BACKGROUND:
            player_app_toggle_pause_in_background(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN: player_app_toggle_fullscreen(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_SCALING: player_app_cycle_present_scaling(app, 1); break;
        case PLAYER_UI_SETTINGS_CYCLE_PRESET:
            player_app_cycle_graphics_preset(app, choice_index < 0 ? -1 : 1);
            break;
        case PLAYER_UI_SETTINGS_VOLUME_DOWN: player_app_adjust_volume(app, -5); break;
        case PLAYER_UI_SETTINGS_VOLUME_UP: player_app_adjust_volume(app, 5); break;
        case PLAYER_UI_SETTINGS_TOGGLE_MOVING_ICONS: player_app_toggle_moving_icons(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_UI_SOUNDS: player_app_toggle_ui_sounds(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_LAUNCHER_THEME: player_ui_cycle_launcher_theme(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_MUSIC: player_app_toggle_launcher_music(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC: player_app_toggle_launcher_game_music(app); break;
        case PLAYER_UI_SETTINGS_SAVE_BACKUPS_DOWN:
            player_app_adjust_save_backup_keep(app, -1);
            break;
        case PLAYER_UI_SETTINGS_SAVE_BACKUPS_UP:
            player_app_adjust_save_backup_keep(app, 1);
            break;
        case PLAYER_UI_SETTINGS_MUSIC_VOLUME_DOWN:
            player_app_adjust_launcher_music_volume(app, -5);
            break;
        case PLAYER_UI_SETTINGS_MUSIC_VOLUME_UP:
            player_app_adjust_launcher_music_volume(app, 5);
            break;
        case PLAYER_UI_SETTINGS_MOVE_SHOW:
            if (s_move.thread) app->move.open = true;
            else player_review_move(&app->move, PLAYER_MOVE_SHOW);
            break;
        case PLAYER_UI_SETTINGS_MOVE_NEXT: player_review_move(&app->move, PLAYER_MOVE_NEXT); break;
        case PLAYER_UI_SETTINGS_MOVE_USE: player_review_move(&app->move, PLAYER_MOVE_USE); break;
        case PLAYER_UI_SETTINGS_MOVE_REMOVE: player_review_move(&app->move, PLAYER_MOVE_REMOVE); break;
        case PLAYER_UI_SETTINGS_MOVE_RESTART: player_review_move(&app->move, PLAYER_MOVE_RESTART); break;
        case PLAYER_UI_SETTINGS_MOVE_CONFIRM: player_move_start(app); break;
        case PLAYER_UI_SETTINGS_OPEN_PERFORMANCE: player_app_open_performance_page(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_PERFORMANCE: player_app_toggle_performance_mode(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_GPU_KILL_VARIANTS: player_app_toggle_gpu_kill_variants(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_GPU_PREWARM: player_app_toggle_gpu_prewarm(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_GPU_STARTUP_CHECK: player_app_toggle_gpu_startup_check(app); break;
        case PLAYER_UI_SETTINGS_OPEN_ACCESSIBILITY:
            player_app_set_view(app, VIEW_ACCESSIBILITY_SETTINGS);
            break;
        case PLAYER_UI_SETTINGS_CYCLE_INTERFACE_SIZE: player_app_cycle_interface_size(app); break;
        case PLAYER_UI_SETTINGS_LANGUAGE: player_app_cycle_language(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_TEXT_SIZE: player_app_cycle_text_size(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_ICON_SIZE:
            app->settings.icon_size = (app->settings.icon_size + 1) % 3;
            (void)player_app_persist_settings(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_ACE: player_app_set_view(app, VIEW_ACE_SETTINGS); break;
        case PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE: player_app_enhanced_page_cycle_mode(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART:
            if (arg < (size_t)PLAYER_PART_COUNT) player_app_enhanced_page_cycle_part(app, (int)arg);
            break;
        case PLAYER_UI_SETTINGS_SET_PLAY_MODE:
            player_app_enhanced_page_set_mode(app, choice_index);
            break;
        case PLAYER_UI_SETTINGS_SET_ENHANCED_PART:
            if (arg < (size_t)PLAYER_PART_COUNT)
                player_app_enhanced_page_set_part(app, (int)arg, choice_index);
            break;
        case PLAYER_UI_SETTINGS_CYCLE_HIGH_CONTRAST: player_app_cycle_high_contrast_focus(app); break;
        case PLAYER_UI_SETTINGS_CYCLE_REDUCE_MOTION: player_app_cycle_reduce_motion(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_FULLSCREEN:
            player_app_toggle_launcher_fullscreen(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_CONTROLLER:
            input_settings_open_for_disc(&app->input_settings, player_app_selected_disc_id(app));
            player_app_set_view(app, VIEW_CONTROLLER_SETTINGS);
            break;
        case PLAYER_UI_SETTINGS_OPEN_ONLINE:
            app->local_play_notice[0] = '\0';
            player_app_set_view(app, VIEW_ONLINE_SETTINGS);
            (void)player_app_local_play_ask_again(app); /* Local play's card says something new */
            break;
        case PLAYER_UI_SETTINGS_OPEN_NOTICES: player_open_notices(app, false); break;
        case PLAYER_UI_SETTINGS_OPEN_REMOVE_TOOLS:
            player_app_set_view(app, VIEW_CONFIRM_REMOVE_TOOLS);
            break;
        case PLAYER_UI_SETTINGS_DONE:
            (void)player_app_persist_settings(app);
            player_app_set_view(app, VIEW_LIBRARY);
            break;
        case PLAYER_UI_SETTINGS_BACK:
            if (app->active_view == VIEW_ACE_SETTINGS) player_app_close_enhanced_page(app);
            else if (app->active_view == VIEW_PSP_FONTS) player_app_close_fonts_page(app);
            else if (app->active_view == VIEW_CHEAT_DB || app->active_view == VIEW_CHEAT_DB_BUSY ||
                     app->active_view == VIEW_CHEAT_DB_CONFIRM) player_cheat_db_close(app);
            else if (app->active_view == VIEW_ONLINE_PLAY_SETTINGS ||
                     app->active_view == VIEW_ONLINE_CHECK) {
                player_app_set_view(app, VIEW_ONLINE_SETTINGS);
            } else if (app->active_view == VIEW_ONLINE_PLAY_CARD) {
                player_app_online_play_card_back(app);
            } else if (app->active_view == VIEW_ONLINE_PLAY_SERVERS) {
                player_app_online_play_leave_servers(app);
            } else if (app->steam_art_settings_open) {
                player_app_show_steam_art_settings(app, false);
            } else if (app->active_view == VIEW_ACHIEVEMENTS_CARD) {
                player_app_achievements_card_not_now(app);
            } else if (app->active_view == VIEW_ACHIEVEMENTS_SIGN_IN) {
                player_app_close_achievements_sign_in(app);
            } else if (app->active_view == VIEW_PREREQ_ABOUT) {
                player_app_close_notices(app);
            } else if (app->active_view == VIEW_CONFIRM_FACTORY_RESET && app->factory_delete_asked) {
                player_app_set_view(app, VIEW_CONFIRM_FACTORY_RESET);
            } else player_app_set_view(app, VIEW_SETTINGS);
            break;
        case PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY: player_online_play_open_page(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_ONLINE_PLAY:
            /* Off: the card for the server in use. On: off at once. */
            player_app_set_online_play(app, !app->settings.online_play);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_CROSS_PLAY:
            player_app_toggle_multiplayer_cross_play(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY_SERVERS:
        case PLAYER_UI_SETTINGS_ONLINE_PLAY_CHANGE_SERVER:
            player_online_play_open_servers(app);
            break;
        case PLAYER_UI_SETTINGS_PICK_ONLINE_PLAY_SERVER: {
            const char *host = player_online_play_row_host(app, choice_index);
            if (host) (void)player_app_open_online_play_card(app, host);
            break;
        }
        case PLAYER_UI_SETTINGS_REFRESH_ONLINE_PLAY_SERVERS:
            player_online_play_list_start(app, true);
            break;
        case PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON:
            /* The card page shows one card: Local play's while local_play_card is set. */
            if (app->local_play_card) (void)player_app_local_play_turn_on(app);
            else (void)player_app_online_play_turn_on(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_LOCAL_PLAY:
            /* Off: the card. On: off at once (#4085). */
            player_app_set_local_play(app, !app->settings.local_play);
            break;
        case PLAYER_UI_SETTINGS_ROOM_DETAILS: player_app_set_local_play(app, true); break;
        case PLAYER_UI_SETTINGS_DISCOVER: player_app_discovery_request(app); break;
        case PLAYER_UI_SETTINGS_PICK_ROOM:
            if ((unsigned)choice_index < app->discovery.count)
                (void)player_app_local_play_card_join(app, app->discovery.rooms[choice_index].address);
            break;
        case PLAYER_UI_SETTINGS_LOCAL_PLAY_HOST_HERE: (void)player_app_local_play_card_host(app); break;
        case PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW: player_app_online_play_not_now(app); break;
        case PLAYER_UI_SETTINGS_NEW_CONSOLE_ID: player_online_play_new_console_id(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_NEWS:
            player_app_toggle_online_feature(app, 0);
            if (!app->settings.online_news) player_news_clear(app);
            break;
        case PLAYER_UI_SETTINGS_REFRESH_NEWS:
            if (app->settings.online_news && !app->news_job) app->news_state = NK_NEWS_IDLE;
            break;
        case PLAYER_UI_SETTINGS_OPEN_NEWS_LINK:
            if (app->settings.online_news && choice_index >= 0 &&
                (size_t)choice_index < app->news_feed.count) {
                const char *url = app->news_feed.items[choice_index].link;
                if (nk_news_link_allowed(url)) player_open_link(app, NK_UI_STR(ABOUT_NEWS), url);
            }
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_REPORTS: player_app_toggle_online_feature(app, 1); break;
        case PLAYER_UI_SETTINGS_TOGGLE_DEVELOPER:
            player_app_set_developer_mode(app, !app->settings.developer_mode);
            break;
        case PLAYER_UI_SETTINGS_OPEN_DEVELOPER_LOG: (void)player_app_open_developer_log(app); break;
        case PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS:
            (void)player_app_request_license_folder(app);
            break;
        case PLAYER_UI_SETTINGS_OPEN_DOC_LICENSE:
            (void)player_app_open_license_document(app, PLAYER_LICENSE_DOC_LICENSE);
            break;
        case PLAYER_UI_SETTINGS_OPEN_DOC_NOTICE:
            (void)player_app_open_license_document(app, PLAYER_LICENSE_DOC_NOTICE);
            break;
        case PLAYER_UI_SETTINGS_OPEN_DOC_CREDITS:
            (void)player_app_open_license_document(app, PLAYER_LICENSE_DOC_CREDITS);
            break;
        case PLAYER_UI_SETTINGS_REMOVE_TOOLS: player_app_remove_prerequisites(app); break;
        case PLAYER_UI_SETTINGS_OPEN_FACTORY_RESET:
            player_app_open_factory_reset(app);
            break;
        /* The event loop runs the reset: it owns the background jobs. */
        case PLAYER_UI_SETTINGS_FACTORY_RESET: app->request_factory_reset = true; break;
        case PLAYER_UI_SETTINGS_OPEN_FACTORY_DELETE: player_app_open_factory_delete(app); break;
        case PLAYER_UI_SETTINGS_TOGGLE_FACTORY_DELETE_EXTRA:
            player_app_toggle_factory_delete_extra(app);
            break;
        case PLAYER_UI_SETTINGS_FACTORY_DELETE:
            app->request_factory_delete = app->factory_delete_asked;
            break;
        case PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE: player_app_set_view(app, VIEW_BUILD_CACHE); break;
        case PLAYER_UI_SETTINGS_TOGGLE_SHARE_LIBRARIES:
            player_app_toggle_share_system_libraries(app);
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_BUILD_WHEN_ADDED:
            player_app_toggle_build_when_added(app);
            break;
        case PLAYER_UI_SETTINGS_CYCLE_BUILD_SPEED: player_app_cycle_build_speed(app); break;
        case PLAYER_UI_SETTINGS_CHOOSE_TEXPACK: player_app_begin_texpack_pick(app); break;
        case PLAYER_UI_SETTINGS_REMOVE_TEXPACK: player_app_clear_enhanced_page_pack(app); break;
        case PLAYER_UI_SETTINGS_STEP_RENDER_SCALE:
            player_app_enhanced_page_step_render_scale(app, choice_index);
            break;
        case PLAYER_UI_SETTINGS_ADD_TEXPACK_ZIP: (void)player_app_texpack_zip_ask(app); break;
        case PLAYER_UI_SETTINGS_CANCEL_TEXPACK_ZIP: app->texpack_zip.cancel = true; break;
        case PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES:
            player_app_clear_shared_library_cache(app);
            break;
        case PLAYER_UI_SETTINGS_KEEP_TOOLS: player_app_set_view(app, VIEW_BUILD_CACHE); break;
        case PLAYER_UI_SETTINGS_OPEN_FONTS:
            player_app_refresh_font_status(app);
            player_app_set_view(app, VIEW_PSP_FONTS);
            break;
        case PLAYER_UI_SETTINGS_IMPORT_FONTS: app->request_font_folder_picker = true; break;
        case PLAYER_UI_SETTINGS_IMPORT_DISC_FONTS:
            if (s_content_import && s_content_import->font) {
                content_import_refused(app, true, "Wait for the current font import to finish.");
            } else {
                (void)player_app_fonts_import_from_disc(app);
            }
            break;
        case PLAYER_UI_SETTINGS_TOGGLE_FONT_DETAILS:
            if (app->active_view == VIEW_PSP_FONTS) app->fonts_page_details = !app->fonts_page_details;
            break;
        case PLAYER_UI_SETTINGS_REMOVE_FONTS: player_app_ask_remove_fonts(app); break;
        case PLAYER_UI_SETTINGS_KEEP_FONTS: player_app_answer_remove_fonts(app, false); break;
        case PLAYER_UI_SETTINGS_CONFIRM_REMOVE_FONTS: player_app_answer_remove_fonts(app, true); break;
        case PLAYER_UI_SETTINGS_PSP_FONTS: (void)player_app_fonts_import_from_psp(app); break;
        case PLAYER_UI_SETTINGS_NONE:
        default:
            break;
    }
}

/* The controller settings controls, through input_settings. */
static void player_ui_controller_apply(PlayerApp *app, PlayerUiControllerOp op,
                                       size_t control) {
    InputSettingsState *input = &app->input_settings;
    switch (op) {
        case PLAYER_UI_CONTROLLER_REBIND:
            if (control >= (size_t)INPUT_CONTROL_TOTAL_COUNT ||
                !input_settings_control_bindable(input, (int)control)) {
                break;
            }
            /* Choosing the button that is waiting stops the wait. */
            if (input->capturing && input->capture_control == (int)control) {
                input_settings_cancel_capture(input);
            } else {
                (void)input_settings_start_capture(input, (int)control);
            }
            break;
        case PLAYER_UI_CONTROLLER_DEADZONE_DOWN:
            (void)input_settings_adjust_deadzone(input, -1, -1000);
            break;
        case PLAYER_UI_CONTROLLER_DEADZONE_UP:
            (void)input_settings_adjust_deadzone(input, -1, 1000);
            break;
        case PLAYER_UI_CONTROLLER_TRIGGER_DOWN:
            (void)input_settings_adjust_trigger_threshold(input, -1000);
            break;
        case PLAYER_UI_CONTROLLER_TRIGGER_UP:
            (void)input_settings_adjust_trigger_threshold(input, 1000);
            break;
        case PLAYER_UI_CONTROLLER_CALIBRATE: (void)input_settings_start_calibration(input); break;
        case PLAYER_UI_CONTROLLER_STICK:
            input_settings_set_stick(input, !input_settings_stick_is_right(input));
            break;
        case PLAYER_UI_CONTROLLER_RESET:
            /* The defaults of the device shown: the other device keeps its own. */
            input_settings_reset_device_to_defaults(input);
            break;
        case PLAYER_UI_CONTROLLER_SHOW_CONTROLLER:
            input_settings_set_device(input, INPUT_DEVICE_CONTROLLER);
            break;
        case PLAYER_UI_CONTROLLER_SHOW_KEYBOARD:
            input_settings_set_device(input, INPUT_DEVICE_KEYBOARD);
            break;
        /* Mouse aiming (#1791): each change is written with the mapping, as a binding is. */
        case PLAYER_UI_CONTROLLER_AIM_OPEN: input_settings_open_aim(input); break;
        case PLAYER_UI_CONTROLLER_AIM_DONE: input_settings_close_aim(input); break;
        case PLAYER_UI_CONTROLLER_AIM_TOGGLE:
            (void)input_settings_set_aim_mouse(input, !input->profile.aim.mouse);
            break;
        case PLAYER_UI_CONTROLLER_AIM_SPEED_DOWN:
            (void)input_settings_step_aim_sensitivity(input, -1);
            break;
        case PLAYER_UI_CONTROLLER_AIM_SPEED_UP:
            (void)input_settings_step_aim_sensitivity(input, 1);
            break;
        case PLAYER_UI_CONTROLLER_AIM_SMOOTHING_DOWN:
            (void)input_settings_step_aim_smoothing(input, -1);
            break;
        case PLAYER_UI_CONTROLLER_AIM_SMOOTHING_UP:
            (void)input_settings_step_aim_smoothing(input, 1);
            break;
        case PLAYER_UI_CONTROLLER_AIM_INVERT_X:
            (void)input_settings_toggle_aim_invert(input, NK_PSP_AXIS_ANALOG_X);
            break;
        case PLAYER_UI_CONTROLLER_AIM_INVERT_Y:
            (void)input_settings_toggle_aim_invert(input, NK_PSP_AXIS_ANALOG_Y);
            break;
        /* The second stick's buttons (#1791), written the same way. */
        case PLAYER_UI_CONTROLLER_AIM_TARGET: input_settings_toggle_aim_second_stick(input); break;
        case PLAYER_UI_CONTROLLER_SECOND_OPEN: input_settings_open_second_stick(input); break;
        case PLAYER_UI_CONTROLLER_SECOND_DONE: input_settings_close_second_stick(input); break;
        case PLAYER_UI_CONTROLLER_SECOND_PREVIOUS:
        case PLAYER_UI_CONTROLLER_SECOND_NEXT:
            (void)input_settings_step_second_stick_button(
                input, (NkPspStickDir)control, op == PLAYER_UI_CONTROLLER_SECOND_NEXT ? 1 : -1);
            break;
        case PLAYER_UI_CONTROLLER_SECOND_DEADZONE_DOWN:
        case PLAYER_UI_CONTROLLER_SECOND_DEADZONE_UP:
            (void)input_settings_step_second_stick_deadzone(
                input, op == PLAYER_UI_CONTROLLER_SECOND_DEADZONE_UP ? 1 : -1);
            break;
        case PLAYER_UI_CONTROLLER_SECOND_PRESS_DOWN:
        case PLAYER_UI_CONTROLLER_SECOND_PRESS_UP:
            (void)input_settings_step_second_stick_threshold(
                input, op == PLAYER_UI_CONTROLLER_SECOND_PRESS_UP ? 1 : -1);
            break;
        case PLAYER_UI_CONTROLLER_BACK:
        case PLAYER_UI_CONTROLLER_CLOSE:
            /* Leaving the page writes what is not on disk yet, a failed write included.
               If that fails, the page stays once to say so; Back again leaves without
               saving. */
            if (!player_leave_controls(app)) break;
            player_app_set_view(app, op == PLAYER_UI_CONTROLLER_BACK ? VIEW_SETTINGS
                                                                     : VIEW_LIBRARY);
            break;
        case PLAYER_UI_CONTROLLER_TOGGLE_SCOPE:
            player_app_toggle_controls_scope(app);
            break;
        case PLAYER_UI_CONTROLLER_SHOW_OTHER_MAPPING:
            (void)input_settings_show_other_mapping(input, player_app_selected_disc_id(app));
            break;
        case PLAYER_UI_CONTROLLER_TOGGLE_TOUCH_PAD:
            input_settings_toggle_touch_pad(input);
            break;
        case PLAYER_UI_CONTROLLER_LAYOUT_OPEN:
            input_settings_cancel_capture(input);
            input->touch_open = true;
            break;
        case PLAYER_UI_CONTROLLER_LAYOUT_CHANGED: input->dirty = true; break;
        case PLAYER_UI_CONTROLLER_LAYOUT_DONE: input->touch_open = false; break;
        case PLAYER_UI_CONTROLLER_TOGGLE_CONFIRM:
            player_app_toggle_confirm_button(app);
            /* The button held for Back is the other one now. */
            s_pad_back_hold.down = false;
            input_settings_set_note(input, app->settings.confirm_east
                                               ? NK_UI_STR(ADAPTER_CONTROL_MENU_SELECT_RIGHT)
                                               : NK_UI_STR(ADAPTER_CONTROL_MENU_SELECT_BOTTOM));
            break;
        case PLAYER_UI_CONTROLLER_SETUP_SKIP:
            (void)input_settings_pad_setup_skip(input);
            break;
        case PLAYER_UI_CONTROLLER_SETUP_CANCEL:
            input_settings_pad_setup_cancel(input);
            break;
        case PLAYER_UI_CONTROLLER_CALIBRATION_FINISH:
            (void)input_settings_finish_calibration_extremes(input);
            break;
        case PLAYER_UI_CONTROLLER_CALIBRATION_ACCEPT:
            (void)input_settings_accept_calibration(input);
            break;
        case PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL:
            input_settings_cancel_calibration(input);
            break;
        case PLAYER_UI_CONTROLLER_SETUP_START:   /* player_pad_setup_begin, which has the joystick */
        case PLAYER_UI_CONTROLLER_NONE:
        default:
            break;
    }
}

/* The developer log controls. */
static void player_ui_developer_log_apply(PlayerApp *app, PlayerUiDeveloperLogOp op) {
    static char clip[PLAYER_DEV_LOG_LINES * PLAYER_DEV_LOG_LINE_MAX + 1];
    switch (op) {
        case PLAYER_UI_DEVELOPER_LOG_COPY:
            (void)player_dev_log_text(app, clip, sizeof(clip));
            if (SDL_SetClipboardText(clip)) {
                snprintf(app->dev_log.notice, sizeof(app->dev_log.notice), "Copied %zu lines.",
                         player_dev_log_count(app));
            } else {
                snprintf(app->dev_log.notice, sizeof(app->dev_log.notice),
                         "The log could not be copied.");
            }
            break;
        case PLAYER_UI_DEVELOPER_LOG_SAVE: (void)player_dev_log_save(app); break;
        case PLAYER_UI_DEVELOPER_LOG_CLOSE: player_app_close_developer_log(app); break;
        case PLAYER_UI_DEVELOPER_LOG_INSPECT:
            app->dev_log.inspect_layout = !app->dev_log.inspect_layout;
            player_dev_log_add(app, "ui", "layout inspector %s",
                               app->dev_log.inspect_layout ? "on" : "off");
            break;
        case PLAYER_UI_DEVELOPER_LOG_NONE:
        default:
            break;
    }
}

/* Whether the action's title_index is a position in the library list (#4555): the actions
   the library, title page, Remove, Stop and queue controls raise for one game. Every other
   action's title_index is unused or means something else (a settings part, a controller slot),
   and the error card's report actions find their game from the error itself. */
static bool player_ui_action_names_game(const PlayerUiAction *action) {
    switch (action->kind) {
        case PLAYER_UI_ACTION_PRIMARY:
        case PLAYER_UI_ACTION_OPEN_SAVE_FOLDER:
        case PLAYER_UI_ACTION_REMOVE_CONFIRM:
        case PLAYER_UI_ACTION_REPORT_PROBLEM:
        case PLAYER_UI_ACTION_CHECK_INPUT_AGAIN:
        case PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER:
        case PLAYER_UI_ACTION_CHOOSE_INPUT_FILES:
        case PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE:
        case PLAYER_UI_ACTION_REPLACE_ANDROID_PACKAGE:
        case PLAYER_UI_ACTION_HIDE_FONT_NOTE:
            return true;
        case PLAYER_UI_ACTION_QUEUE:
            return (PlayerUiQueueOp)action->primary != PLAYER_UI_QUEUE_RESUME &&
                   (PlayerUiQueueOp)action->primary != PLAYER_UI_QUEUE_PAUSE;
        case PLAYER_UI_ACTION_REBUILD:
            return (PlayerUiRebuildOp)action->primary == PLAYER_UI_REBUILD_TITLE;
        default:
            return false;
    }
}

static void player_run_stop_older_saves(PlayerRun *run);
static void player_removal_start(PlayerRun *run, int game_index, unsigned also);
static void player_calibration_bind(PlayerRun *run, const PlayerApp *app);
static bool player_run_inbox_changed(const PlayerRun *run);

static void player_pad_setup_begin(PlayerRun *run);

static void player_ui_nk_apply_action(PlayerRun *run, PlayerApp *app,
                                     const PlayerUiAction *action) {
    int index;
    /* Most frames carry no action, and its title_index is 0: selecting that
       index here made every open title page show the first game (#1301). */
    if (app == NULL || action == NULL || action->kind == PLAYER_UI_ACTION_NONE) return;
    /* A change can arrive after layout, including while an expose action is held. */
    if ((action->kind == PLAYER_UI_ACTION_PLAY_ONLINE ||
         (action->kind == PLAYER_UI_ACTION_PRIMARY && action->primary == PLAYER_UI_PRIMARY_PLAY)) &&
        player_run_inbox_changed(run)) return;
    player_app_android_file_note_end(app);
    if (action->kind == PLAYER_UI_ACTION_QUIT) {
        /* The question the player answered already said what a running game loses. */
        if (player_app_close_decision(app, true) == PLAYER_CLOSE_QUIT) app->should_quit = true;
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_LEAVE_FULL_SCREEN) {
        if (app->settings.launcher_fullscreen) player_app_toggle_launcher_fullscreen(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_WIZARD) {
        if ((unsigned)action->primary == PLAYER_UI_WIZARD_MAP) {
            player_pad_setup_begin(run);
            if (input_settings_pad_setup_active(&app->input_settings)) {
                app->wizard.mapping = true;
                player_app_set_view(app, VIEW_CONTROLLER_SETTINGS);
            }
        } else player_ui_wizard_apply(app, (PlayerUiWizardOp)action->primary);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_DISC) {
        player_ui_disc_apply(app, (PlayerUiDiscOp)action->primary);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_SETTINGS) {
        const PlayerUiSettingsOp op = (PlayerUiSettingsOp)action->primary;
        if (op == PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS ||
            op == PLAYER_UI_SETTINGS_SIGN_IN_ACHIEVEMENTS ||
            op == PLAYER_UI_SETTINGS_SIGN_OUT_ACHIEVEMENTS ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_AGREE ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_NOT_NOW ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_IN_CANCEL ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_OUT_CONFIRM ||
            op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_STAY) {
            player_achievements_settings_action(run, op);
        } else if (op == PLAYER_UI_SETTINGS_OPEN_STEAM_ART ||
                   op == PLAYER_UI_SETTINGS_TAKE_STEAM_ART_KEY ||
                   op == PLAYER_UI_SETTINGS_STEAM_ART_TURN_ON ||
                   op == PLAYER_UI_SETTINGS_STEAM_ART_TURN_OFF ||
                   op == PLAYER_UI_SETTINGS_STEAM_ART_REMOVE_KEY) {
            player_steam_art_settings_action(run, op);
        } else if (op == PLAYER_UI_SETTINGS_TOGGLE_GO_OFFLINE) {
            player_app_set_go_offline(app, !nk_offline());
            player_follow_go_offline(run);
        } else {
            /* The page measures the folder this deletes. */
            if (op == PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES) player_run_stop_storage(run);
            if (op == PLAYER_UI_SETTINGS_MOVE_CONFIRM) player_run_stop_older_saves(run);
            player_ui_settings_apply(app, op, action->title_index, action->choice_index);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CONTROLLER) {
        if ((PlayerUiControllerOp)action->primary == PLAYER_UI_CONTROLLER_SETUP_START) {
            player_pad_setup_begin(run);
            return;
        }
        player_ui_controller_apply(app, (PlayerUiControllerOp)action->primary,
                                   action->title_index);
        if ((PlayerUiControllerOp)action->primary == PLAYER_UI_CONTROLLER_CALIBRATE) {
            player_calibration_bind(run, app);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_DEVELOPER_LOG) {
        player_ui_developer_log_apply(app, (PlayerUiDeveloperLogOp)action->primary);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_DISC_VERIFY) {
        /* The library's disc check line: the worker sees the cancel in main's loop. */
        if ((PlayerUiDiscVerifyOp)action->primary == PLAYER_UI_DISC_VERIFY_CANCEL) {
            player_app_disc_check_cancel(app);
        } else if ((PlayerUiDiscVerifyOp)action->primary == PLAYER_UI_DISC_VERIFY_HIDE) {
            player_app_disc_check_hide_note(app);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_QUEUE) {
        /* The build queue: the title page's Add to queue and Remove from
           queue, and the queue screen's Up, Down, Remove, and Pause or Resume. */
        PlayerUiQueueOp op = (PlayerUiQueueOp)action->primary;
        if (op == PLAYER_UI_QUEUE_RESUME) {
            (void)player_app_build_queue_resume(app);
        } else if (op == PLAYER_UI_QUEUE_PAUSE) {
            (void)player_app_build_queue_pause(app);
        } else if (action->title_index < (size_t)app->game_count) {
            int index = (int)action->title_index;
            const char *disc_id = app->games[index].disc_id;
            if (action->choice_index >= 0 && (op == PLAYER_UI_QUEUE_REMOVE ||
                op == PLAYER_UI_QUEUE_EARLIER || op == PLAYER_UI_QUEUE_LATER)) {
                int at = action->choice_index;
                if (at < app->rebuild_queue.count &&
                    strcmp(app->rebuild_queue.entries[at].disc_id, disc_id) == 0) {
                    (void)player_app_build_queue_edit(app, at, op == PLAYER_UI_QUEUE_REMOVE ? 0
                        : op == PLAYER_UI_QUEUE_EARLIER ? -1 : 1);
                }
            } else if (op == PLAYER_UI_QUEUE_ADD) {
                (void)player_app_build_queue_add(app, index);
            } else if (op == PLAYER_UI_QUEUE_REMOVE) {
                (void)player_app_build_queue_remove(app, disc_id);
            } else if (op == PLAYER_UI_QUEUE_EARLIER || op == PLAYER_UI_QUEUE_LATER) {
                (void)player_app_build_queue_move(app, disc_id,
                                                  op == PLAYER_UI_QUEUE_EARLIER ? -1 : 1);
            }
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_REBUILD) {
        /* Games an older Nakagawa built: the prompt, the library banner, the
           launch reminder and the title page's Rebuild. */
        PlayerUiRebuildOp op = (PlayerUiRebuildOp)action->primary;
        if (op == PLAYER_UI_REMOVE_PREVIOUS || op == PLAYER_UI_GO_BACK) {
            if (!player_app_previous_action(app, (int)action->title_index, op == PLAYER_UI_GO_BACK))
                player_app_set_error(app, "RUNTIME_PACKAGE_NOT_READY", NK_UI_STR(GAME_PREVIOUS),
                                     NK_UI_STR(GAME_PREVIOUS_FAILED), NK_UI_STR(TITLE_BACK), VIEW_LIBRARY);
            return;
        }
        if (action->choice_index == 1) {
            if (op == PLAYER_UI_REBUILD_ALL) {
                (void)player_app_rebuild_packages(app, NULL, NULL);
            } else if (op == PLAYER_UI_REBUILD_NOW && player_app_rebuild_reminder_visible(app)) {
                (void)player_app_rebuild_packages(app, app->outdated.reminder_game.disc_id,
                                                   app->outdated.reminder_game.iso_path);
            } else if (op == PLAYER_UI_REBUILD_TITLE && action->title_index < (size_t)app->game_count) {
                (void)player_app_rebuild_packages(app, app->games[action->title_index].disc_id,
                                                   app->games[action->title_index].iso_path);
            }
            return;
        }
        switch (op) {
            case PLAYER_UI_REBUILD_ALL:
                if (player_app_rebuild_prompt_visible(app)) {
                    player_app_rebuild_prompt_answer(app, true);
                } else {
                    (void)player_app_rebuild_all(app);
                }
                break;
            case PLAYER_UI_REBUILD_LATER:
                player_app_rebuild_prompt_answer(app, false);
                break;
            case PLAYER_UI_REBUILD_HIDE_BANNER:
                player_app_rebuild_banner_dismiss(app);
                break;
            case PLAYER_UI_REBUILD_NOW:
                player_app_rebuild_reminder_rebuild_now(app);
                break;
            case PLAYER_UI_REBUILD_PLAY_ANYWAY:
                player_app_rebuild_reminder_play_anyway(app);
                break;
            case PLAYER_UI_REBUILD_TITLE:
                if (action->title_index < (size_t)app->game_count) {
                    app->selected_game_index = (int)action->title_index;
                    (void)player_app_rebuild_package(app, (int)action->title_index);
                }
                break;
            case PLAYER_UI_REBUILD_NONE:
            default:
                break;
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_STALL_KEEP_WAITING) {
        player_app_keep_waiting_for_stalled_game(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_STALL_STOP_GAME) {
        player_app_stop_stalled_game(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_HIDE_RENDER_NOTICE) {
        player_app_hide_render_notice(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_HIDE_FONT_NOTE) {
        player_app_hide_font_note(app, (int)action->title_index);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS) {
        /* The font note's Get fonts from my PSP: the PSP fonts page, then the same search
           for a PSP as that page's own button; the page shows what it found. */
        player_app_font_note_open_fonts(app);
        (void)player_app_fonts_import_from_psp(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_FONT_NOTE_CHOOSE_FONTS) {
        /* The font note's Choose font files, where no PSP can be found by USB (#4034): the
           PSP fonts page with its font picker, as that page's own Choose font files. */
        player_app_font_note_open_fonts(app);
        app->request_font_folder_picker = true;
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CHECK_INPUT_AGAIN) {
        /* The title page's Check again (#308): the same build check, now,
           whatever its cache holds; the disc is not added again. */
        if (action->title_index < (size_t)app->game_count) {
            (void)player_app_build_package_preflight(app, (int)action->title_index, true);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CHOOSE_INPUT_FILES) {
        (void)player_app_input_files_ask(app, (int)action->title_index);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE) {
        /* The title page's Choose exported file (#4212): the picker opens in the next frame. */
        (void)player_app_android_file_ask(app, (int)action->title_index);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_PLAY_ONLINE) {
        (void)player_app_play_online(app, (int)action->title_index);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_REPLACE_ANDROID_PACKAGE) {
        /* The inbox notice's Replace and play (#4498): it asks first; then the launch replaces
           the installed package only once the inbox's passes Import's check, and starts the game. */
        (void)player_app_request_replace_and_play(app, (int)action->title_index);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ADD_BUILD) {
        player_app_add_build_answer(app, action->choice_index == 1);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_UPDATE_QUESTION) {
        const bool yes = action->choice_index == 1;
        player_app_update_question_answer(app, yes);
        if (app->active_view == VIEW_SETUP_WIZARD) {
            app->wizard.updates_answered = true;
            player_app_wizard_next(app);
        }
        /* The check at start, now. A check already made in this run keeps its result. */
        if (yes && app->update.phase == PLAYER_UPDATE_IDLE) {
            app->update.from_start = true;
            player_update_start(app, PLAYER_UPDATE_JOB_CHECK);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ONLINE_UPDATE) {
        /* As on the Updates page: a copy the Windows installer put in place updates through the
           next release's Setup. */
        const bool updates_itself = nk_update_download_supported() &&
                                    !nk_update_installed_by_setup(app->install_root);
        if (player_app_online_update_answer(app, (PlayerOnlineUpdateAnswer)action->choice_index,
                                            updates_itself))
            player_update_open_release_page(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER) {
        const char *path = app->package_build_preflight.action_folder;
        if (action->title_index < (size_t)app->game_count && path[0]) {
            (void)nk_platform_mkdir_p_private(path);
            (void)player_app_request_open_folder(app, path);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CANCEL_IMPORT) {
        app->content_import_cancel_requested = true;
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_COLLECTION) {
        PlayerCollection *list = &app->collection;
        switch (action->choice_index) {
        case PLAYER_UI_COLLECTION_TICK:
            player_collection_tick(app, action->title_index);
            break;
        case PLAYER_UI_COLLECTION_ADD:
            if (!player_collection_add(app))
                snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_FAILED));
            break;
        case PLAYER_UI_COLLECTION_SETUP:
            if (!player_collection_setup(app)) snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_QUEUE));
            break;
        case PLAYER_UI_COLLECTION_PENDING:
            player_collection_close(app);
            if (!player_collection_pending(app, -1))
                player_app_disc_picker_failed(app, NK_UI_STR(COLLECTION_STOP));
            break;
        case PLAYER_UI_COLLECTION_AGAIN: {
            const char *folder = app->settings.collection_folder;
            player_collection_close(app);
            player_start_collection(app, &folder, 1);
            break;
        }
        case PLAYER_UI_COLLECTION_FILES:
        case PLAYER_UI_COLLECTION_FOLDER:
            player_collection_close(app);
            app->request_game_folder = action->choice_index == PLAYER_UI_COLLECTION_FOLDER;
            app->request_file_picker = true;
            break;
        case PLAYER_UI_COLLECTION_CLOSE:
            player_collection_close(app);
            break;
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ADD_DISC) {
        app->collection.phase = PLAYER_COLLECTION_CHOOSE;
        player_app_set_view(app, VIEW_INSPECTING);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_WELCOME) {
        app->settings.welcome_done = true;
        (void)player_app_persist_settings(app);
        if (action->choice_index == 3) app->request_game_folder = app->request_file_picker = true;
        if (action->choice_index == 0) player_app_start_setup_wizard(app);
        else app->update_question_held = true;   /* nor in a setup started later in this run */
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_START_WIZARD) {
        player_app_start_setup_wizard(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_OPEN_SETTINGS) {
        player_app_set_view(app, VIEW_SETTINGS);
        return;
    }
    /* The build, build tool download and error screens. */
    if (action->kind == PLAYER_UI_ACTION_CANCEL_BUILD ||
        action->kind == PLAYER_UI_ACTION_PREREQ_CANCEL) {
        player_app_back_from_build(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_KEEP_JOB ||
        action->kind == PLAYER_UI_ACTION_CONFIRM_CANCEL_JOB) {
        player_app_answer_cancel_job(app, action->kind == PLAYER_UI_ACTION_CONFIRM_CANCEL_JOB);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_LEAVE_BUILD) {
        player_app_set_view(app, VIEW_LIBRARY);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_BUILD_DETAILS) {
        uint64_t build = app->build_session.session_generation;
        app->build_details_generation = app->build_details_generation == build ? 0u : build;
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_PREREQ_ACCEPT) {
        player_app_prereq_accept(app, app->prerequisites.bootstrap_python);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ERROR_RECOVER) {
        player_app_error_recover(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_CANCEL_SAVES_MOVE) {
        player_app_cancel_saves_move(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ERROR_RETRY && player_app_open_error_folder(app)) return;
    if (action->kind == PLAYER_UI_ACTION_ERROR_RETRY) {
        /* Restart game or Try again: the same launch and build the Library runs. What it
           shows stays: a new card, or the one that says the game has left the library. */
        (void)player_app_retry_from_error(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ERROR_COPY) {
        player_ui_copy_error_details(app);
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_ERROR_REPORT ||
        action->kind == PLAYER_UI_ACTION_ERROR_SEE_REPORTS ||
        action->kind == PLAYER_UI_ACTION_ERROR_KNOWN_ISSUE) {
        if (player_error_offers_report(&app->last_error)) {
            player_ui_open_report_link(
                app, action->kind,
                player_app_error_subject_index(app, &app->last_error),
                &app->last_error);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_REPORT_PROBLEM) {
        if (action->title_index < (size_t)app->game_count) {
            player_ui_open_report_link(app, action->kind, (int)action->title_index, NULL);
        }
        return;
    }
    if (action->kind == PLAYER_UI_ACTION_OPEN_NOTICES) {
        player_open_notices(app, true);
        return;
    }
    if (action->title_index >= (size_t)app->game_count) return;
    index = (int)action->title_index;
    if (app->request_launch && app->request_launch_index != index)
        player_app_discard_launch_request(app);
    app->selected_game_index = index;
    if (action->kind == PLAYER_UI_ACTION_OPEN_SAVE_FOLDER) {
        player_ui_open_save_folder(app, action->title_index);
    } else if (action->kind == PLAYER_UI_ACTION_REMOVE_CONFIRM) {
        /* Remove from library (#1304): what Nakagawa built goes with it, the
           saves and the disc copy (#2003) only when the dialog's box was ticked. */
        unsigned picked = (unsigned)action->primary;
        unsigned also = ((picked & PLAYER_UI_REMOVE_ALSO_SAVES) ? PLAYER_REMOVE_ALSO_SAVES : 0u) |
                        ((picked & PLAYER_UI_REMOVE_ALSO_DISC_COPY) ? PLAYER_REMOVE_ALSO_DISC_COPY
                                                                    : 0u) |
                        ((picked & PLAYER_UI_REMOVE_WITHOUT_BACKUP) ? PLAYER_REMOVE_WITHOUT_BACKUP
                                                                    : 0u);
        player_removal_start(run, index, also);
    } else if (action->kind == PLAYER_UI_ACTION_PRIMARY) {
        switch (action->primary) {
            case PLAYER_UI_PRIMARY_PLAY:
                (void)player_app_request_play(app, index);
                break;
            case PLAYER_UI_PRIMARY_BUILD:
                (void)player_app_start_package_build(app, index);
                break;
            case PLAYER_UI_PRIMARY_REBUILD:
                (void)player_app_rebuild_package(app, index);
                break;
            case PLAYER_UI_PRIMARY_RETRY_PACKAGE_CHECK:
                app->request_package_status_retry = true;
                break;
            case PLAYER_UI_PRIMARY_STOP_GAME:
                player_app_stop_game(app);
                break;
            case PLAYER_UI_PRIMARY_NONE:
            default:
                break;
        }
    }
}

/* nk_ui draws the frame at the window's real size, from the output's pixels. */
static bool player_run_sign_in_pending(const PlayerRun *run);
static size_t player_run_unsent_unlocks(const PlayerRun *run);
static bool player_run_window_seen(const PlayerRun *run);
static void player_run_ask_cover_art(PlayerRun *run);

static void player_render_active_ui(PlayerRun *run, PlayerUiNk *next_ui, PlayerApp *app,
                                    SDL_Renderer *renderer, SDL_Window *window) {
    PlayerUiAction action = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    player_ui_nk_set_window_seen(next_ui, player_run_window_seen(run));
    /* The sign-in form's SIGN IN waits while a sign-in is on its way (#1316). */
    app->achievements_sign_in_pending = player_run_sign_in_pending(run);
    player_run_ask_cover_art(run);
    /* The Account row waits only when sign-out would discard no queued unlocks and
     * complete at once. Give its button the current queue count before drawing. */
    size_t unsent_unlocks = player_run_unsent_unlocks(run);
    app->achievements_unsent = unsent_unlocks;
    if (app->achievements_sign_out_asked)
        player_app_refresh_achievements_sign_out(app, unsent_unlocks);
    bool drawn = player_ui_nk_view_active(next_ui, app) &&
                 player_ui_nk_render(next_ui, app, renderer, window, &action);
    if (player_ui_nk_last_presented(next_ui) && player_ui_nk_presented_count(next_ui) == 1)
        player_host_startup("firstPicture");
    /* An action the frame committed (its dialog already closed) runs even when
       the frame could not be drawn. */
    if (drawn || action.kind != PLAYER_UI_ACTION_NONE) {
        player_ui_nk_apply_action(run, app, &action);
    }
    /* Settings can cover About without popping its route. Require an About
     * frame that is still visible after applying the action. */
    if (drawn && player_view_is_library(app->active_view) && player_ui_nk_about_open(next_ui))
        player_news_start(app);
    if (drawn && player_view_is_library(app->active_view) && player_run_window_seen(run) &&
        player_ui_nk_player_counts_open(next_ui)) {
        player_counts_page(app);
    }
    if (!drawn) {
        /* The launcher draws every view (player_ui_nk_draws_view); a frame it
           could not draw is cleared. */
        (void)SDL_SetRenderDrawColor(renderer, 11u, 15u, 20u, 255u);
        (void)SDL_RenderClear(renderer);
    }
}

/* The scripted-event harness for the UI regression tests is in player_ui_test.c. */

enum {
    PLAYER_STAGING_EVENT_PROGRESS = 1,
    PLAYER_STAGING_EVENT_COMPLETE = 2
};

enum { PLAYER_PACKAGE_STATUS_EVENT_CODE = 0x50534348 };

typedef struct {
    SDL_Thread *thread;
    int game_index;
    uint64_t cache_generation;
    uint64_t build_session_generation;
    uint64_t round;
    bool force;
    bool prior_status_valid;
    bool prior_identity_valid;
    bool status_unchanged;
    bool identity_valid;
    bool runtime_available;
    bool identity_changed_during_validation;
    /* Set only when the completion event could not be queued. The UI thread
       polls this so a lost hand-off finishes the job instead of leaving the
       card pending for the rest of the session. */
    SDL_AtomicInt handoff_failed;
    char runtime_root[MAX_PATH_LEN];
    char showcase_root[MAX_PATH_LEN];
    char prior_identity[65];
    char package_identity[65];
    char reason[2048];
    NkLaunchEnhancementSources enhancement_sources;
    NkRuntimePackageInfo package_info;
    PlayerOnlinePackageFacts online;
    GameRecord game;
    NkRuntimePackageStatus status;
    PlayerUiTestCatalog catalog_test;
} PlayerPackageStatusJob;


static bool player_package_status_push_completion(SDL_Event *event) {
    if (player_ui_test_drop_worker_event()) return false;
    return SDL_PushEvent(event) != 0;
}

/* Set once the launcher is closing. Package validation polls it while it
   hashes, so closing the window during the startup package check does not
   wait for every check to finish (launcher review B5). */
static SDL_AtomicInt s_player_closing;

static bool player_closing(void *user) {
    (void)user;
    return SDL_GetAtomicInt(&s_player_closing) != 0;
}

/* Unpacking and reading the Redump list takes 50 to 100 ms on a PC and longer on a handheld
   (#1731), so an ordinary start leaves it to this worker. Until it is done the games keep the
   disc labels of the last session. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    PlayerDiscListRead read;
} PlayerDiscListJob;

static int SDLCALL player_disc_list_thread_main(void *userdata) {
    PlayerDiscListJob *job = (PlayerDiscListJob *)userdata;
    player_disc_list_read(&job->read);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

static PlayerDiscListJob *player_disc_list_start(PlayerApp *app) {
    PlayerDiscListJob *job = (PlayerDiscListJob *)calloc(1, sizeof(*job));
    if (job) {
        player_app_disc_list_paths(app, &job->read);
        job->thread = SDL_CreateThread(player_disc_list_thread_main, "nakagawa-disc-list", job);
        if (job->thread) return job;
        free(job);
    }
    player_app_disc_list_load(app);
    return NULL;
}

static PlayerDiscListJob *player_disc_list_poll(PlayerApp *app, PlayerDiscListJob *job,
                                                bool closing) {
    if (!job || (!closing && !SDL_GetAtomicInt(&job->done))) return job;
    SDL_WaitThread(job->thread, NULL);
    player_app_disc_list_take(app, &job->read);
    free(job);
    return NULL;
}

/* Which games an older Nakagawa built (player_app_outdated_scan_*). The first
   scan of a session hashes this player's own source tree (about 20 MB), so it
   runs here; later scans only read each package.json. One at a time, polled
   from the loop; the hashing stops when the launcher closes. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    PlayerOutdatedScan scan;
} PlayerOutdatedScanJob;

static int SDLCALL player_outdated_scan_thread_main(void *userdata) {
    PlayerOutdatedScanJob *job = (PlayerOutdatedScanJob *)userdata;
    if (!job) return 1;
    player_outdated_scan_run(&job->scan);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

/* Applies a finished scan and starts the next one asked for. closing waits
   for a running scan and applies nothing. */
static PlayerOutdatedScanJob *player_outdated_scan_poll(PlayerApp *app,
                                                        PlayerOutdatedScanJob *job,
                                                        bool closing) {
    if (job) {
        if (!closing && !SDL_GetAtomicInt(&job->done)) return job;
        if (job->thread) SDL_WaitThread(job->thread, NULL);
        if (!closing) player_app_outdated_scan_finish(app, &job->scan, NK_PLAYER_VERSION);
        free(job);
        job = NULL;
    }
    if (closing || !app->outdated.scan_requested || player_app_removal_running(app)) return NULL;
    job = (PlayerOutdatedScanJob *)calloc(1, sizeof(*job));
    if (!job) return NULL;
    if (!player_app_outdated_scan_begin(app, &job->scan)) {
        free(job);
        return NULL;
    }
    job->thread = SDL_CreateThread(player_outdated_scan_thread_main,
                                   "nakagawa-package-age", job);
    if (!job->thread) {
        /* Bounded work: without a worker it runs once here. */
        player_outdated_scan_run(&job->scan);
        SDL_SetAtomicInt(&job->done, 1);
    }
    return job;
}

static int SDLCALL player_package_status_thread_main(void *userdata) {
    PlayerPackageStatusJob *job = (PlayerPackageStatusJob *)userdata;
    if (!job) return 1;
    player_ui_test_package_gate_wait(&job->game);
    player_ui_test_delay_package_status_worker(player_closing);
    char default_root[NK_MAX_PATH];
    const char *root = NULL;
    if (player_game_is_showcase(&job->game) && job->showcase_root[0]) {
        root = job->showcase_root;
    } else if (job->runtime_root[0]) {
        root = job->runtime_root;
    } else if (nk_platform_get_app_data_dir(default_root, sizeof(default_root))) {
        root = default_root;
    }

    if (root && !player_game_is_showcase(&job->game)) player_previous_recover(root, &job->game);
    char before_identity[65] = "";
    bool before_valid = root && nk_launch_runtime_package_cache_identity_for_launch(
        root, &job->game, &job->enhancement_sources, before_identity);
    if (!job->force && job->prior_status_valid && job->prior_identity_valid &&
        before_valid && strcmp(before_identity, job->prior_identity) == 0) {
        job->status_unchanged = true;
        job->identity_valid = true;
        snprintf(job->package_identity, sizeof(job->package_identity), "%s",
                 before_identity);
    } else if (root) {
        job->status = player_runtime_package_status_check(
            root, &job->game, &job->enhancement_sources, &job->package_info,
            job->reason, sizeof(job->reason));
        job->runtime_available = player_runtime_available(job->status, &job->game, root);
    } else {
        job->status = NK_RUNTIME_PACKAGE_MISSING;
        snprintf(job->reason, sizeof(job->reason),
                 "Per-user data directory is unavailable; package discovery cannot run.");
    }

    if (job->runtime_available) {
        char data_reason[1024] = "";
        NkLaunchDataRootStatus data_status = nk_launch_game_data_root_status(
            root, &job->game, NULL, 0, data_reason, sizeof(data_reason));
        if (data_status != NK_LAUNCH_DATA_ROOT_READY &&
            data_status != NK_LAUNCH_DATA_ROOT_NOT_REQUIRED) {
            job->runtime_available = false;
            if (data_reason[0]) {
                snprintf(job->reason, sizeof(job->reason), "%s", data_reason);
            }
        }
    }

    player_online_package_facts_read(root, &job->game,
                                     job->status == NK_RUNTIME_PACKAGE_OK && job->runtime_available,
                                     job->status_unchanged ? NULL : &job->package_info,
                                     &job->online);

    player_ui_test_catalog_run_worker(&job->catalog_test, &job->game, job->status, root);

    if (!job->status_unchanged) {
        char after_identity[65] = "";
        bool after_valid = root && nk_launch_runtime_package_cache_identity_for_launch(
            root, &job->game, &job->enhancement_sources, after_identity);
        job->identity_valid = after_valid;
        job->identity_changed_during_validation =
            (before_valid && after_valid && strcmp(before_identity, after_identity) != 0) ||
            (job->game.enhancement_package_id[0] && before_valid != after_valid);
        if (after_valid) {
            snprintf(job->package_identity, sizeof(job->package_identity), "%s",
                     after_identity);
        }
    }
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.code = PLAYER_PACKAGE_STATUS_EVENT_CODE;
    event.user.data1 = job;
    if (!player_package_status_push_completion(&event)) {
        /* The result is computed and stays valid; only the notification was
           lost. Publish that fact and let the UI thread finish the job. */
        SDL_SetAtomicInt(&job->handoff_failed, 1);
        fprintf(stderr, "[PLAYER] Package status for %s could not be queued; "
                "the launcher will apply it from the worker result.\n",
                job->game.disc_id);
    }
    return 0;
}

static void player_package_status_queue_game(PlayerApp *app, int game_index,
                                             bool force,
                                             bool requested[MAX_LIBRARY_GAMES],
                                             bool force_requested[MAX_LIBRARY_GAMES]) {
    player_app_package_status_queue_game(app, game_index, force, SDL_GetTicks(), requested,
                                         force_requested);
}

static void player_package_status_queue_all(PlayerApp *app,
                                            bool requested[MAX_LIBRARY_GAMES],
                                            bool force_requested[MAX_LIBRARY_GAMES]) {
    if (!app) return;
    for (int i = 0; i < app->game_count; i++) {
        player_package_status_queue_game(app, i, false, requested,
                                         force_requested);
    }
}

/* Picks the next queued title to check (player_app_package_status_pick) from the titles the
   launcher shows; while no launcher view is drawn, any queued title goes. */
static int player_package_status_pick(const PlayerApp *app, const PlayerUiNk *next_ui,
                                      const bool requested[MAX_LIBRARY_GAMES],
                                      const bool force_requested[MAX_LIBRARY_GAMES]) {
    int shown[PLAYER_UI_SHOWN_TITLES_MAX] = {0};
    bool shown_only = player_ui_nk_view_active(next_ui, app);
    size_t shown_count = shown_only ? player_ui_nk_shown_titles(next_ui, shown,
                                                                PLAYER_UI_SHOWN_TITLES_MAX)
                                    : 0u;
    return player_app_package_status_pick(app, shown_only, shown, shown_count, requested,
                                          force_requested);
}

static bool player_package_status_start_next(
    PlayerApp *app, const PlayerUiNk *next_ui, PlayerPackageStatusJob **job_slot,
    bool requested[MAX_LIBRARY_GAMES], bool force_requested[MAX_LIBRARY_GAMES],
    const char build_check_disc_id[MAX_DISC_ID_LEN],
    uint64_t build_check_session_generation,
    uint64_t build_check_cache_generation,
    bool *build_check_pending,
    uint64_t package_status_round) {
    if (!app || !job_slot || *job_slot) return false;
    if (player_app_removal_running(app)) return false; /* its packages are being deleted */
    (void)build_check_cache_generation;
    int index = player_package_status_pick(app, next_ui, requested, force_requested);
    if (index < 0) return false;

    PlayerPackageStatusJob *job =
        (PlayerPackageStatusJob *)calloc(1, sizeof(*job));
    if (!job) return false;
    job->game_index = index;
    job->cache_generation = app->runtime_package_cache_generation;
    job->round = package_status_round;
    job->force = force_requested[index];
    job->game = app->games[index];
    if (job->game.enhancement_package_id[0]) {
        player_app_enhancement_sources(app, &job->enhancement_sources);
    }
    if (build_check_pending && *build_check_pending &&
        build_check_disc_id &&
        strcmp(build_check_disc_id, job->game.disc_id) == 0 &&
        build_check_session_generation != 0 &&
        app->build_session.session_generation == build_check_session_generation) {
        /* Only the card the build was made for, not another image of its disc ID. */
        job->build_session_generation = player_app_build_check_generation(app, index);
    }
    player_ui_test_catalog_begin(&job->catalog_test);
    snprintf(job->runtime_root, sizeof(job->runtime_root), "%s",
             app->runtime_root);
    snprintf(job->showcase_root, sizeof(job->showcase_root), "%s",
             app->showcase_root);
    PlayerRuntimePackageCacheEntry *cached =
        &app->runtime_package_cache[index];
    cached->explicit_retry_pending = false;
    if (job->build_session_generation &&
        (player_app_rebuild_queue_owns_build(app) || player_app_build_is_pinned(app))) {
        if (!player_app_rebuild_check_target(app, index, &job->game)) {
            /* Another image of this disc is being checked. */
            job->build_session_generation = 0;
        } else if (job->game.enhancement_package_id[0]) {
            player_app_enhancement_sources(app, &job->enhancement_sources);
        }
    }
    bool same_game = player_runtime_package_cache_entry_is_for(cached, &job->game);
    if (same_game) {
        job->prior_status_valid = cached->status_valid;
        job->prior_identity_valid = cached->identity_valid;
        job->status = cached->status;
        job->runtime_available = cached->runtime_available;
        job->online = cached->online;
        snprintf(job->prior_identity, sizeof(job->prior_identity), "%s",
                 cached->package_identity);
    }
    requested[index] = false;
    force_requested[index] = false;
    /* The same rule as player_package_status_queue_game: a title with a status keeps it while a
       periodic re-check runs, so its card does not blink back to CHECKING on every rescan. A title
       with no status yet, a check the user asked for and a forced check (after a build or a
       staging) still show the check in flight. */
    if (!same_game || !cached->status_valid || job->force) {
        player_app_runtime_package_cache_mark_pending(app, index);
    }
    if (player_ui_test_fail_package_check_thread(index, &job->game)) {
        job->thread = NULL;
    } else {
        job->thread = SDL_CreateThread(player_package_status_thread_main,
                                       "nakagawa-package-status", job);
    }
    if (!job->thread) {
        player_ui_test_catalog_release(&job->catalog_test);
        player_app_runtime_package_cache_mark_failed(app, index,
                                                     SDL_GetTicks());
        fprintf(stderr,
                "[PLAYER] Package status for %s is unresolved because its "
                "worker could not start; use Retry Package Check.\n",
                job->game.disc_id);
        if (job->build_session_generation != 0 && app->active_view != VIEW_ERROR) {
            /* Let the user see the unresolved card and retry. Keep the build
               check identity latched so a successful retry still completes
               the normal post-build library transition. */
            if (app->active_view != VIEW_ERROR)
                player_app_set_view_by_launcher(app, VIEW_LIBRARY);
        }
        free(job);
        return false;
    }
    *job_slot = job;
    if (job->build_session_generation) {
        player_ui_test_report_build_check_start(app, next_ui, index, job->force);
    }
    return true;
}

static void player_package_status_finish(PlayerApp *app,
                                         PlayerPackageStatusJob **job_slot,
                                         bool requested[MAX_LIBRARY_GAMES],
                                         bool force_requested[MAX_LIBRARY_GAMES],
                                         char build_check_disc_id[MAX_DISC_ID_LEN],
                                         uint64_t *build_check_session_generation,
                                         uint64_t *build_check_cache_generation,
                                         bool *build_check_pending) {
    if (!app || !job_slot || !*job_slot) return;
    PlayerPackageStatusJob *job = *job_slot;
    /* A result after a build goes into the library, which a removal is changing: it waits, and
       player_package_status_recover_lost_handoff takes it once the removal is over (#5531).
       A manual build also changes the view, so wait for the open error card to close. */
    if (player_app_removal_running(app) ||
        (app->active_view == VIEW_ERROR && job->build_session_generation &&
         !player_app_rebuild_queue_owns_build(app))) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (!SDL_GetAtomicInt(&job->handoff_failed) && player_app_removal_running(app))
            player_ui_test_package_handoff(&job->game, true, job->thread == NULL);
#endif
        SDL_SetAtomicInt(&job->handoff_failed, 1);
        return;
    }
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    const bool card_open = app->active_view == VIEW_ERROR && job->build_session_generation != 0;
    ErrorState open_card;
    if (card_open) open_card = app->last_error;
    player_ui_test_catalog_report(&job->catalog_test, job->status);
    /* A title whose package variant changed while the check ran is not this
       result's title: the other variant has its own package. Of two images of
       a disc ID, the one checked. */
    int current_index = player_app_find_package_card(app, &job->game);
    bool cache_generation_matches =
        job->cache_generation == app->runtime_package_cache_generation;
    /* Any completed worker result resolves a prior worker-start failure for
       this title. A stale cache generation requires revalidation, not a
       permanent failure badge that outranks that later result. */
    if (current_index >= 0) {
        player_app_runtime_package_worker_start_failed_clear(app, &job->game);
    }
    /* The build may be for a different package than PLAY. Settle that
       exact session without publishing its result to the selected card. A build whose
       game has gone is the queue step's to retire (#4485). */
    int build_card = player_app_build_check_card(app);
    if (build_card >= 0 && build_card != current_index &&
        build_check_pending && *build_check_pending &&
        build_check_cache_generation && job->build_session_generation &&
        job->build_session_generation == app->rebuild_queue.build_generation &&
        player_app_rebuild_queue_owns_build(app)) {
        *build_check_pending = false;
        *build_check_cache_generation = 0;
        player_app_rebuild_queue_build_checked(app, job->status == NK_RUNTIME_PACKAGE_OK &&
                                                    job->runtime_available);
        player_package_status_queue_game(app, build_card, true, requested, force_requested);
    } else if (build_card >= 0 && build_card != current_index &&
               build_check_pending && *build_check_pending &&
               build_check_cache_generation && job->build_session_generation &&
               job->build_session_generation == app->pinned_build_generation &&
               player_app_build_is_pinned(app)) {
        /* Play online's build of the original game, while PLAY starts the Ace package: it ends
           like any build, on the game's page or with the card that says why it can't be used. */
        *build_check_pending = false;
        *build_check_cache_generation = 0;
        player_app_build_check_reported(app);
        if (job->status == NK_RUNTIME_PACKAGE_OK && job->runtime_available) {
            player_app_set_view(app, PLAYER_VIEW_READY_LIBRARY);
        } else {
            player_app_set_package_revalidation_error(app, job->reason,
                                                      app->build_session.log_file_path);
        }
        player_package_status_queue_game(app, build_card, true, requested, force_requested);
    }
    if (current_index >= 0 && cache_generation_matches) {
        if (job->status == NK_RUNTIME_PACKAGE_OK && job->runtime_available) {
            app->games[current_index].is_prepared = true;
            app->games[current_index].status = NK_STATUS_PREPARED;
        } else if (!job->runtime_available &&
                   app->games[current_index].is_prepared) {
            app->games[current_index].is_prepared = false;
            if (app->games[current_index].assets_staged) {
                app->games[current_index].status =
                    NK_STATUS_SUPPORTED_PREPARATION;
            }
        }
        player_app_runtime_package_cache_store(
            app, current_index, &job->game, job->identity_valid,
            job->package_identity, job->status, job->runtime_available,
            SDL_GetTicks());
        player_app_runtime_package_cache_set_reason(app, current_index, job->reason);
        player_app_runtime_package_cache_set_online(app, current_index, &job->online);
        if (!job->status_unchanged) {
            player_app_package_build(app, current_index, &job->package_info);
        }
        if (job->identity_changed_during_validation) {
            player_package_status_queue_game(app, current_index, true,
                                             requested, force_requested);
        }
    } else if (current_index >= 0) {
        /* The worker result belongs to an invalidated cache generation. Its
           failure side record was cleared above; claim a fresh result now. */
        player_package_status_queue_game(app, current_index, false,
                                         requested, force_requested);
    }

    /* The finished job owns the build's outcome only when it is still the same
       disc: a library edit between the build and its check can move the entry,
       and the index it had then is not an identity. Nor is the package: another
       image of the disc can name the same one (#4485). */
    bool handles_build = build_check_pending && *build_check_pending &&
                         current_index >= 0 && build_check_disc_id &&
                         strcmp(build_check_disc_id, job->game.disc_id) == 0 &&
                         build_check_session_generation &&
                         *build_check_session_generation != 0 &&
                         job->build_session_generation ==
                             *build_check_session_generation &&
                         player_app_build_check_generation(app, current_index) ==
                             *build_check_session_generation;
    /* The ordinary cache update above still describes the package on disk.
       Only a successful build may take the result as its own. */
    if (handles_build) {
        *build_check_pending = false;
        *build_check_cache_generation = 0;
        /* The build queue goes on only now (#4558). */
        player_app_build_check_reported(app);
        handles_build = player_app_build_ready_for_check(app);
    }
    if (handles_build) {
        player_ui_test_report_post_build_validation(
            (int)job->status, job->reason, job->build_session_generation,
            app->build_session.session_generation);
    }
    if (handles_build) {
        /* A Rebuild all build ends in the queue: the user stays where they
           are, and a failed check leaves the old package, which still plays. */
        bool queued_build = player_app_rebuild_queue_owns_build(app);
        /* Keep the completed session identity as a one-shot latch. The build
           state remains complete after its view changes, and the main loop
           must not queue the same post-build validation again. */
        if (queued_build && !(job->status == NK_RUNTIME_PACKAGE_OK && job->runtime_available)) {
            player_app_rebuild_queue_build_checked(app, false);
            if (app->active_view == VIEW_BUILDING_PACKAGE) {
                player_app_set_view(app, VIEW_LIBRARY);
            }
        } else if (job->status == NK_RUNTIME_PACKAGE_OK && job->runtime_available) {
            app->games[current_index].is_prepared = true;
            app->games[current_index].status = NK_STATUS_PREPARED;
            nk_library_add_or_update(&app->library,
                                     &app->games[current_index]);
            player_app_sync_library(app);
            current_index = player_app_find_package_card(app, &job->game);
            if (current_index >= 0) {
                player_app_runtime_package_cache_store(
                    app, current_index, &job->game, job->identity_valid,
                    job->package_identity, job->status,
                    job->runtime_available, SDL_GetTicks());
                player_app_runtime_package_cache_set_reason(app, current_index,
                                                            job->reason);
                player_app_runtime_package_cache_set_online(app, current_index, &job->online);
                if (!job->status_unchanged) {
                    player_app_package_build(app, current_index, &job->package_info);
                }
            }
            if (queued_build) {
                player_app_rebuild_queue_build_checked(app, true);
                if (app->active_view == VIEW_BUILDING_PACKAGE) {
                    player_app_set_view(app, VIEW_LIBRARY);
                }
            } else {
                player_app_set_view_by_launcher(app, PLAYER_VIEW_READY_LIBRARY);
            }
            player_ui_test_report_post_build_transition(app, job->game.disc_id,
                                                        current_index);
        } else {
            player_app_set_package_revalidation_error(
                app, job->reason, app->build_session.log_file_path);
        }
    }
    if (card_open) player_app_defer_background_result(app, &open_card);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (SDL_GetAtomicInt(&job->handoff_failed))
        player_ui_test_package_handoff(&job->game, player_app_removal_running(app), job->thread == NULL);
#endif
    free(job);
    *job_slot = NULL;
}

/* A worker that could not queue its completion event has no other way to
   announce it, so the UI thread finishes the job from the result the worker
   already computed. Ignoring this would leave the card claiming
   "CHECKING PACKAGE..." for the rest of the session with no job slot free. */
static void player_package_status_recover_lost_handoff(
    PlayerApp *app,
    PlayerPackageStatusJob **job_slot,
    bool requested[MAX_LIBRARY_GAMES], bool force_requested[MAX_LIBRARY_GAMES],
    char build_check_disc_id[MAX_DISC_ID_LEN],
    uint64_t *build_check_session_generation,
    uint64_t *build_check_cache_generation,
    bool *build_check_pending) {
    if (!app || !job_slot || !*job_slot) return;
    if (!SDL_GetAtomicInt(&(*job_slot)->handoff_failed)) return;
    player_package_status_finish(app, job_slot, requested, force_requested,
                                 build_check_disc_id,
                                 build_check_session_generation,
                                 build_check_cache_generation,
                                 build_check_pending);
}

static bool copy_bounded_text(char *destination, size_t destination_size,
                              const char *source) {
    return nk_shared_text_copy(destination, destination_size, source,
                               NK_SHARED_TEXT_COPY_REQUIRE_FIT);
}

typedef struct {
    SDL_Thread *thread;
    SDL_Mutex *mutex;
    PlayerStagePlan plan;
    bool cancel_requested;
    bool finished;
    bool completion_handled;
    NkResult result;
    int percent;
    size_t files_extracted;
    size_t total_files;
    char current_file[4096];
    char error_message[1024];
    char prepared_root[NK_MAX_PATH];
    PlayerStageTitleOutcome outcome;
    PlayerStageSummary summary;
} PlayerStagingJob;

#define PLAYER_STAGE_PROFILE_UNAVAILABLE \
    "[STAGE_PROFILE_UNAVAILABLE] This game's title settings could not be read, " \
    "so its files were not set up. Add the disc again from the library."

/* Record a finished staging run on the inspected game. */
static bool player_take_staged_title(PlayerApp *app, const char *prepared_root,
                                     const PlayerStageSummary *summary) {
    if (!copy_bounded_text(app->inspecting_game.prepared_root,
                           sizeof(app->inspecting_game.prepared_root),
                           prepared_root)) return false;
    app->inspecting_game.assets_staged = true;
    app->inspecting_game.extracted_asset_count = summary->extracted_asset_count;
    app->inspecting_game.extracted_audio_count = summary->extracted_audio_count;
    app->inspecting_game.extracted_visual_count = summary->extracted_visual_count;
    app->inspecting_game.extracted_layout_count = summary->extracted_layout_count;
    app->inspecting_game.is_prepared = false;
    app->inspecting_game.status = NK_STATUS_SUPPORTED_PREPARATION;
    copy_bounded_text(app->wizard.staging_root, sizeof(app->wizard.staging_root),
                      prepared_root);
    return true;
}

static void staging_push_event(PlayerStagingJob *job, int code) {
    if (!job) return;
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.code = code;
    event.user.data1 = job;
    /* A refused push is not retried: player_frame_requests finishes a job whose
       worker is done, so a lost completion still ends the extraction. The UI-test
       build models SDL refusing the completion push. */
    if (code == PLAYER_STAGING_EVENT_COMPLETE && player_ui_test_drop_worker_event()) return;
    (void)SDL_PushEvent(&event);
}

static bool staging_cancelled(void *userdata) {
    PlayerStagingJob *job = (PlayerStagingJob *)userdata;
    if (!job || !job->mutex) return true;
    SDL_LockMutex(job->mutex);
    bool cancelled = job->cancel_requested;
    SDL_UnlockMutex(job->mutex);
    return cancelled;
}

static void staging_progress(const char *current_path, int percent,
                             size_t files_extracted, size_t total_files,
                             void *userdata) {
    PlayerStagingJob *job = (PlayerStagingJob *)userdata;
    if (!job || !job->mutex) return;
    bool changed;
    SDL_LockMutex(job->mutex);
    changed = job->percent != percent || job->files_extracted != files_extracted ||
              job->total_files != total_files ||
              strcmp(job->current_file, current_path ? current_path : "") != 0;
    job->percent = percent;
    job->files_extracted = files_extracted;
    job->total_files = total_files;
    snprintf(job->current_file, sizeof(job->current_file), "%s",
             current_path ? current_path : "");
    SDL_UnlockMutex(job->mutex);
    if (changed) staging_push_event(job, PLAYER_STAGING_EVENT_PROGRESS);
}

static int SDLCALL staging_thread_main(void *userdata) {
    PlayerStagingJob *job = (PlayerStagingJob *)userdata;
    if (!job) return -1;
    PlayerStageCallbacks callbacks;
    callbacks.is_cancelled = staging_cancelled;
    callbacks.on_progress = staging_progress;
    callbacks.userdata = job;

    char error_message[sizeof(job->error_message)];
    char prepared_root[sizeof(job->prepared_root)];
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome = PLAYER_STAGE_TITLE_STAGED;
    NkResult result = player_stage_title(&job->plan.request, &callbacks, &summary,
                                         &outcome, prepared_root,
                                         sizeof(prepared_root), error_message,
                                         sizeof(error_message));
    SDL_LockMutex(job->mutex);
    job->result = result;
    job->summary = summary;
    job->outcome = outcome;
    snprintf(job->prepared_root, sizeof(job->prepared_root), "%s", prepared_root);
    snprintf(job->error_message, sizeof(job->error_message), "%s", error_message);
    job->finished = true;
    SDL_UnlockMutex(job->mutex);
    staging_push_event(job, PLAYER_STAGING_EVENT_COMPLETE);
    return result == NK_OK ? 0 : 1;
}

static void request_staging_cancel(PlayerStagingJob *job) {
    if (!job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    job->cancel_requested = true;
    SDL_UnlockMutex(job->mutex);
}

static bool start_staging_job(PlayerApp *app, PlayerStagingJob **job_slot) {
    if (!app || !job_slot || !app->inspecting_game.iso_path[0]) return false;
    if (*job_slot) {
        if (!(*job_slot)->completion_handled) return false;
        SDL_DestroyMutex((*job_slot)->mutex);
        free(*job_slot);
        *job_slot = NULL;
    }
    PlayerStagingJob *job = (PlayerStagingJob *)calloc(1, sizeof(*job));
    if (!job) {
        player_app_wizard_finish_extraction(app, NK_ERROR_OUT_OF_MEMORY,
                                            "Could not allocate the staging worker.");
        return false;
    }
    if (!player_app_build_stage_plan(app, &app->inspecting_game, &job->plan)) {
        free(job);
        player_app_wizard_finish_extraction(app, NK_ERROR_UNSUPPORTED_TITLE,
                                            PLAYER_STAGE_PROFILE_UNAVAILABLE);
        return false;
    }
    job->mutex = SDL_CreateMutex();
    if (!job->mutex) {
        free(job);
        player_app_wizard_finish_extraction(app, NK_ERROR_OUT_OF_MEMORY,
                                            "Could not create the staging worker lock.");
        return false;
    }
    job->thread = SDL_CreateThread(staging_thread_main, "nakagawa-staging", job);
    if (!job->thread) {
        SDL_DestroyMutex(job->mutex);
        free(job);
        player_app_wizard_finish_extraction(app, NK_ERROR_OUT_OF_MEMORY,
                                            "Could not start the staging worker.");
        return false;
    }
    *job_slot = job;
    return true;
}

static void sync_staging_progress(PlayerApp *app, PlayerStagingJob *job) {
    if (!app || !job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    int percent = job->percent;
    size_t files = job->files_extracted;
    size_t total = job->total_files;
    char current[4096];
    snprintf(current, sizeof(current), "%s", job->current_file);
    SDL_UnlockMutex(job->mutex);
    player_app_wizard_set_extraction_progress(app, percent, (int)files,
                                              (int)total, current);
}

/* The worker is done and its result not yet taken: player_frame_requests finishes it
   here when SDL refused the completion event, as it does for a PSN job. */
static bool staging_job_finished(PlayerStagingJob *job) {
    if (!job || !job->mutex || job->completion_handled) return false;
    SDL_LockMutex(job->mutex);
    bool finished = job->finished;
    SDL_UnlockMutex(job->mutex);
    return finished;
}

static void finish_staging_job(PlayerApp *app, PlayerStagingJob *job) {
    if (!app || !job || !job->mutex || job->completion_handled) return;
    SDL_LockMutex(job->mutex);
    NkResult result = job->result;
    char error_message[sizeof(job->error_message)];
    snprintf(error_message, sizeof(error_message), "%s", job->error_message);
    bool finished = job->finished;
    SDL_UnlockMutex(job->mutex);
    if (!finished) return;
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    if (app->pending_content_import &&
        (result == NK_ERROR_CANCELLED || player_app_wizard_cancel_requested(app))) {
        player_app_finish_content_import(app, false);
        app->wizard.step = WIZARD_STEP_SELECT_GAME;
        snprintf(app->wizard.status_message, sizeof(app->wizard.status_message), "Import canceled.");
        job->completion_handled = true;
        return;
    }
    if (result == NK_OK &&
        !player_take_staged_title(app, job->prepared_root, &job->summary)) {
        result = NK_ERROR_IO;
        snprintf(error_message, sizeof(error_message),
                 "The game's folder path is too long for the library record.");
    }
    /* Package status is refreshed by the package worker after this result is
       returned to the UI thread. */
    if (result == NK_OK && !player_app_register_staged_game(app, job->outcome)) {
        result = NK_ERROR_IO;
        snprintf(error_message, sizeof(error_message),
                 "The game's files are in place, but the game could not be saved to the "
                 "library. Check that Nakagawa's data folder is writable, then add the disc again.");
    }
    player_app_wizard_finish_extraction(app, result,
                                        error_message[0] ? error_message : NULL);
    job->completion_handled = true;
}

/* A PSN package's conversion into its disc image (#295 phase 2), on a worker
   like ADD TO LIBRARY staging: progress and completion come back as SDL user
   events (data1 is the job), and the wizard's cancel stops it. A cancel or a
   failure removes the partial file. */
typedef struct {
    SDL_Thread *thread;
    SDL_Mutex *mutex;
    PlayerPsnPackage package;
    bool cancel_requested;
    bool finished;
    bool completion_handled;
    bool ok;
    int percent;
    uint64_t done_bytes;
    uint64_t total_bytes;
    char code[48];
    char message[512];
} PlayerPsnJob;

static void psn_job_push_event(PlayerPsnJob *job, int code) {
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.code = code;
    event.user.data1 = job;
    SDL_PushEvent(&event);
}

static bool psn_job_cancelled(void *userdata) {
    PlayerPsnJob *job = (PlayerPsnJob *)userdata;
    if (!job || !job->mutex) return true;
    SDL_LockMutex(job->mutex);
    bool cancelled = job->cancel_requested;
    SDL_UnlockMutex(job->mutex);
    return cancelled;
}

static void psn_job_progress(uint64_t done_bytes, uint64_t total_bytes, void *userdata) {
    PlayerPsnJob *job = (PlayerPsnJob *)userdata;
    int percent = total_bytes ? (int)((done_bytes * 100u) / total_bytes) : 0;
    bool changed;
    if (!job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    changed = job->percent != percent;
    job->percent = percent;
    job->done_bytes = done_bytes;
    job->total_bytes = total_bytes;
    SDL_UnlockMutex(job->mutex);
    if (changed) psn_job_push_event(job, PLAYER_STAGING_EVENT_PROGRESS);
}

static int SDLCALL psn_job_thread_main(void *userdata) {
    PlayerPsnJob *job = (PlayerPsnJob *)userdata;
    if (!job) return -1;
    PlayerPsnConvertCallbacks callbacks = { psn_job_progress, psn_job_cancelled, job };
    char code[sizeof(job->code)];
    char message[sizeof(job->message)];
    /* A compressed disc image is expanded on the same worker; the package is
       the job's own until it finishes, so its iso_path is filled in here. */
    bool ok = job->package.disc_format != NK_DISC_FORMAT_NONE
        ? player_disc_image_expand(&job->package, &callbacks, code, sizeof(code),
                                   message, sizeof(message))
        : player_psn_package_convert(&job->package, &callbacks, code, sizeof(code),
                                     message, sizeof(message));
    SDL_LockMutex(job->mutex);
    job->ok = ok;
    snprintf(job->code, sizeof(job->code), "%s", code);
    snprintf(job->message, sizeof(job->message), "%s", message);
    job->finished = true;
    SDL_UnlockMutex(job->mutex);
    psn_job_push_event(job, PLAYER_STAGING_EVENT_COMPLETE);
    return ok ? 0 : 1;
}

static void request_psn_cancel(PlayerPsnJob *job) {
    if (!job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    job->cancel_requested = true;
    SDL_UnlockMutex(job->mutex);
}

static bool psn_job_finished(PlayerPsnJob *job) {
    if (!job || !job->mutex || job->completion_handled) return false;
    SDL_LockMutex(job->mutex);
    bool finished = job->finished;
    SDL_UnlockMutex(job->mutex);
    return finished;
}

static void start_psn_job(PlayerApp *app, PlayerPsnJob **job_slot) {
    if (!app || !job_slot) return;
    if (*job_slot) {
        if (!(*job_slot)->completion_handled) return;
        SDL_DestroyMutex((*job_slot)->mutex);
        free(*job_slot);
        *job_slot = NULL;
    }
    PlayerPsnJob *job = (PlayerPsnJob *)calloc(1, sizeof(*job));
    if (job) {
        job->package = app->psn_package;
        snprintf(job->package.library_path, sizeof(job->package.library_path), "%s",
                 app->library.library_path);
        job->mutex = SDL_CreateMutex();
    }
    if (job && job->mutex) {
        job->thread = SDL_CreateThread(psn_job_thread_main, "nakagawa-psn-convert", job);
    }
    if (!job || !job->mutex || !job->thread) {
        if (job && job->mutex) SDL_DestroyMutex(job->mutex);
        free(job);
        bool disc_image = app->psn_package.disc_format != NK_DISC_FORMAT_NONE;
        player_app_psn_conversion_finish(app);
        player_app_finish_content_import(app, false);
        player_show_picked_refusal(app, "INTERNAL_ERROR",
                                   disc_image ? "Disc image not expanded" : "Couldn't convert the PSN file",
                                   disc_image ? "Nakagawa could not start expanding the disc image. Try again."
                                              : "Nakagawa couldn't start converting the PSN file. Try again.");
        return;
    }
    *job_slot = job;
}

static void sync_psn_progress(PlayerApp *app, PlayerPsnJob *job) {
    if (!app || !job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    uint64_t done = job->done_bytes;
    uint64_t total = job->total_bytes;
    SDL_UnlockMutex(job->mutex);
    player_app_psn_conversion_progress(app, done, total);
}

static void finish_psn_job(PlayerApp *app, PlayerPsnJob *job) {
    if (app->active_view == VIEW_ERROR || !psn_job_finished(job)) return;
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    job->completion_handled = true;
    bool cancelled_import = player_app_content_import_matches(app, job->package.pbp_path) &&
                            player_app_wizard_cancel_requested(app);
    player_app_psn_conversion_finish(app);
    if (cancelled_import) {
        player_app_finish_content_import(app, false);
        player_app_psn_conversion_canceled(app, "Import canceled.");
        return;
    }
    if (job->ok && job->package.disc_format != NK_DISC_FORMAT_NONE) {
        printf(job->package.reused ? "[PLAYER] Disc image %s: using its expanded disc image for %s\n"
                                   : "[PLAYER] Disc image %s expanded into %s\n",
               nk_disc_format_extension(job->package.disc_format), job->package.disc_id);
        player_take_picked_disc_from(app, job->package.iso_path, job->package.pbp_path);
    } else if (job->ok) {
        printf("[PLAYER] PSN package %s converted into its disc image\n", job->package.disc_id);
        const char *source = job->package.pbp_path;
        player_take_picked_disc_from(app, job->package.iso_path,
            player_app_content_import_matches(app, source) ||
            player_stage_path_is_imported_disc(source) ? source : NULL);
    } else if (strcmp(job->code, "CANCELLED") == 0) {
        player_app_psn_conversion_canceled(app, job->message);
    } else if (strcmp(job->code, "HOMEBREW_ALREADY_ADDED") == 0) {
        player_app_refuse_homebrew_elsewhere(app, &job->package, NULL, 0u);
    } else if (job->package.disc_format != NK_DISC_FORMAT_NONE) {
        player_show_picked_refusal(app, job->code, player_disc_refusal_title(job->code),
                                   job->message);
    } else {
        player_show_picked_refusal(app, job->code, "Couldn't convert the PSN file", job->message);
    }
    player_app_content_import_inspected(app);
}

static void destroy_psn_job(PlayerPsnJob **job_slot) {
    if (!job_slot || !*job_slot) return;
    PlayerPsnJob *job = *job_slot;
    request_psn_cancel(job);
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    if (job->mutex) SDL_DestroyMutex(job->mutex);
    free(job);
    *job_slot = NULL;
}

/* A disc check (nk_disc_verify.h): one added image, hashed whole on its own
   worker, never the UI thread. Progress and completion come back as SDL user
   events (data1 is the job), and the library's Cancel stops it between 1 MiB
   reads. A cancelled or failed check keeps nothing. */
typedef struct {
    SDL_Thread *thread;
    SDL_Mutex *mutex;
    PlayerDiscCheckItem item;
    bool verified_elsewhere;
    char data_root[NK_MAX_PATH];
    /* The Redump list bundled beside the player (assets/redump); the user's
       import in data_root takes precedence over it. */
    char bundled_dat[NK_MAX_PATH];
    bool cancel_requested;
    bool finished;
    int percent;
    NkDiscVerification check;
} PlayerDiscCheckJob;

static void disc_check_push_event(PlayerDiscCheckJob *job, int code) {
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.code = code;
    event.user.data1 = job;
    SDL_PushEvent(&event);
}

static bool disc_check_cancelled(void *userdata) {
    PlayerDiscCheckJob *job = (PlayerDiscCheckJob *)userdata;
    if (!job || !job->mutex) return true;
    SDL_LockMutex(job->mutex);
    bool cancelled = job->cancel_requested;
    SDL_UnlockMutex(job->mutex);
    return cancelled;
}

static void disc_check_progress(uint64_t done_bytes, uint64_t total_bytes, void *userdata) {
    PlayerDiscCheckJob *job = (PlayerDiscCheckJob *)userdata;
    int percent = total_bytes ? (int)((done_bytes * 100u) / total_bytes) : 0;
    bool changed;
    if (!job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    changed = job->percent != percent;
    job->percent = percent;
    SDL_UnlockMutex(job->mutex);
    if (changed) disc_check_push_event(job, PLAYER_STAGING_EVENT_PROGRESS);
}

static int SDLCALL disc_check_thread_main(void *userdata) {
    PlayerDiscCheckJob *job = (PlayerDiscCheckJob *)userdata;
    if (!job) return -1;
    NkDiscExpandCallbacks callbacks = { disc_check_progress, disc_check_cancelled, job };
    NkDiscVerification check;
    player_ui_test_hold_disc_check();
    bool hashed = nk_disc_verify_image(job->item.iso_path, job->data_root, job->bundled_dat,
                                       job->item.disc_id, job->verified_elsewhere, &callbacks,
                                       &check);
    SDL_LockMutex(job->mutex);
    job->check = check;
    job->finished = true;
    SDL_UnlockMutex(job->mutex);
    disc_check_push_event(job, PLAYER_STAGING_EVENT_COMPLETE);
    return hashed ? 0 : 1;
}

/* The next added image's check, when one waits and nothing it would slow down
   runs (player_app_disc_check_take). */
static void start_disc_check_job(PlayerApp *app, PlayerDiscCheckJob **job_slot) {
    PlayerDiscCheckItem item;
    bool verified_elsewhere = false;
    if (!app || !job_slot || *job_slot) return;
    if (!player_app_disc_check_take(app, &item, &verified_elsewhere)) return;
    NkDiscVerification failed;
    memset(&failed, 0, sizeof(failed));
    failed.result = NK_DISC_VERIFY_READ_FAILED;
    PlayerDiscCheckJob *job = (PlayerDiscCheckJob *)calloc(1, sizeof(*job));
    if (job && !nk_platform_get_app_data_dir(job->data_root, sizeof(job->data_root))) {
        free(job);
        snprintf(failed.reason, sizeof(failed.reason),
                 "Nakagawa's data folder could not be found, so the disc was not checked.");
        player_app_disc_check_finish(app, &failed);
        return;
    }
    if (job) {
        const char *base = SDL_GetBasePath();
        job->item = item;
        job->verified_elsewhere = verified_elsewhere;
        /* No folder (or a path too long) leaves it empty: the import alone is
           used, and with none the reason says no list was found. */
        if (!base || !nk_disc_bundled_dat_path(base, job->bundled_dat, sizeof(job->bundled_dat))) {
            job->bundled_dat[0] = '\0';
        }
        job->mutex = SDL_CreateMutex();
    }
    if (job && job->mutex) {
        job->thread = SDL_CreateThread(disc_check_thread_main, "nakagawa-disc-check", job);
    }
    if (!job || !job->mutex || !job->thread) {
        if (job && job->mutex) SDL_DestroyMutex(job->mutex);
        free(job);
        snprintf(failed.reason, sizeof(failed.reason),
                 "Nakagawa could not start the disc check.");
        player_app_disc_check_finish(app, &failed);
        return;
    }
    *job_slot = job;
}

static void request_disc_check_cancel(PlayerDiscCheckJob *job) {
    if (!job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    job->cancel_requested = true;
    SDL_UnlockMutex(job->mutex);
}

static void sync_disc_check_progress(PlayerApp *app, PlayerDiscCheckJob *job) {
    if (!app || !job || !job->mutex) return;
    SDL_LockMutex(job->mutex);
    int percent = job->percent;
    SDL_UnlockMutex(job->mutex);
    player_app_disc_check_progress(app, percent);
}

/* A finished check's result goes into the library on the UI thread. */
static void finish_disc_check_job(PlayerApp *app, PlayerDiscCheckJob **job_slot) {
    if (!app || !job_slot || !*job_slot) return;
    /* The result goes into the library, which a removal is changing: it waits (#5531). */
    if (player_app_removal_running(app)) return;
    PlayerDiscCheckJob *job = *job_slot;
    SDL_LockMutex(job->mutex);
    bool finished = job->finished;
    NkDiscVerification check = job->check;
    SDL_UnlockMutex(job->mutex);
    if (!finished) return;
    if (job->thread) SDL_WaitThread(job->thread, NULL);
    SDL_DestroyMutex(job->mutex);
    free(job);
    *job_slot = NULL;
    player_app_disc_check_finish(app, &check);
}

static void destroy_disc_check_job(PlayerDiscCheckJob **job_slot) {
    if (!job_slot || !*job_slot) return;
    PlayerDiscCheckJob *job = *job_slot;
    request_disc_check_cancel(job);
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    if (job->mutex) SDL_DestroyMutex(job->mutex);
    free(job);
    *job_slot = NULL;
}

/* The disc check before a build (PlayerBuildDiscCheck, #6154): the image is read whole on this
   worker. The frame takes its answer; a session that no longer waits cancels it, and an answer
   that comes all the same starts nothing (player_app_build_disc_check_finish). */
enum { PLAYER_BUILD_DISC_EVENT_CODE = 0x42444953 };
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt cancel;
    SDL_AtomicInt finished;
    PlayerBuildDiscRequest request;
    PlayerBuildDiscAnswer answer;   /* the worker's until finished */
} PlayerBuildDiscJob;

static bool build_disc_job_cancelled(void *userdata) {
    return SDL_GetAtomicInt(&((PlayerBuildDiscJob *)userdata)->cancel) != 0;
}

static int SDLCALL build_disc_thread_main(void *userdata) {
    PlayerBuildDiscJob *job = (PlayerBuildDiscJob *)userdata;
    player_ui_test_hold_build_disc_check();
    player_build_disc_read(&job->request, build_disc_job_cancelled, job, &job->answer);
    SDL_SetAtomicInt(&job->finished, 1);
    /* Only wakes the frame loop: the job may be gone when this is read, so it isn't named. */
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.code = PLAYER_BUILD_DISC_EVENT_CODE;
    SDL_PushEvent(&event);
    return 0;
}

static void destroy_build_disc_job(PlayerBuildDiscJob **job_slot) {
    PlayerBuildDiscJob *job = *job_slot;
    if (!job) return;
    SDL_SetAtomicInt(&job->cancel, 1);
    SDL_WaitThread(job->thread, NULL);
    player_build_disc_request_free(&job->request);
    free(job);
    *job_slot = NULL;
}

/* One worker at a time: a cancelled one that still waits for its drive holds the next check, not
   the window. */
static void player_build_disc_tick(PlayerApp *app, PlayerBuildDiscJob **job_slot) {
    PlayerBuildDiscJob *job = *job_slot;
    if (job) {
        const bool waits = job->request.program
            ? app->program_check.program == job->request.program &&
              app->program_check.session_generation == job->request.session_generation
            : player_app_build_disc_check_waits(app, job->request.session_generation);
        if (!waits) SDL_SetAtomicInt(&job->cancel, 1);
        /* The answer starts a build from the library, which a removal is changing and a launch
           is reading: it waits for both. */
        if (!SDL_GetAtomicInt(&job->finished) ||
            (waits && (player_app_removal_running(app) || app->launch_pending))) return;
        const PlayerBuildDiscAnswer answer = job->answer;
        destroy_build_disc_job(job_slot);
        app->build_disc_worker = false;
        (void)player_app_build_disc_check_finish(app, &answer);
    }
    PlayerBuildDiscRequest request;
    if (!player_app_build_disc_check_take(app, &request)) return;
    job = (PlayerBuildDiscJob *)calloc(1, sizeof(*job));
    if (job) {
        job->request = request;
        job->thread = SDL_CreateThread(build_disc_thread_main, "nakagawa-build-disc", job);
        if (job->thread) {
            *job_slot = job;
            app->build_disc_worker = true;
            return;
        }
        free(job);
    }
    /* Never fall back to reading the disc on the window thread. */
    if (request.program) {
        app->program_check.program = PLAYER_PROGRAM_NONE;
        app->stage_after_check = false;
    } else player_app_cancel_package_build(app);
    player_build_disc_request_free(&request);
    player_app_set_error(app, "INTERNAL_ERROR", NK_UI_STR(DISC_CHECKING_HEADING),
                         NK_UI_STR(SETTINGS_ONLINE_CHECK_NOT_STARTED),
                         NK_UI_STR(ERROR_BACK_TO_LIBRARY), VIEW_LIBRARY);
}

/* Size labels are snapshots, never work for a draw or an expose. Each tree
   gets its own budget so a large tools folder cannot hide the other sizes. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    char runtime_root[NK_MAX_PATH];
    bool build, covers;
    char shared_size[32], tools_size[32], cover_size[32];
    /* The factory reset's second question (#4318): its folders, NULL for the other sizes. */
    PlayerFactoryDeletePlan *plan;
    bool plan_measured;
    uint64_t plan_bytes, plan_extra_bytes;
} PlayerStorageJob;

typedef struct {
    uint64_t volume, high, low;
} PlayerStorageFileId;

typedef struct {
    char path[NK_MAX_PATH];
    uint64_t bytes, deadline;
    unsigned depth, remaining;
    bool incomplete;
    SDL_AtomicInt *cancel;
    /* Every file seen so far, by identity, so a file with several hard links
       counts once. Open addressing: an all-zero slot is empty. */
    PlayerStorageFileId *seen;
    size_t seen_count, seen_slots;
} PlayerStorageWalk;

static bool player_storage_skipped(const char *name, void *context) {
    PlayerStorageWalk *walk = context;
    (void)name;
    walk->incomplete = true;
    return false;
}

static bool player_storage_id_empty(const PlayerStorageFileId *id) {
    return !(id->volume | id->high | id->low);
}

static size_t player_storage_id_slot(const PlayerStorageFileId *id, size_t slots) {
    uint64_t hash = id->low ^ (id->high * 0x9E3779B97F4A7C15ull) ^ (id->volume * 0xC2B2AE3D27D4EB4Full);
    hash ^= hash >> 31;
    hash *= 0xBF58476D1CE4E5B9ull;
    hash ^= hash >> 29;
    return (size_t)hash & (slots - 1u);
}

/* True for the first name of a file. A file system that gives no identity has
   no hard links to tell apart, so such a file always counts. */
static bool player_storage_first_name(PlayerStorageWalk *walk, const NkDirSizedEntry *entry) {
    PlayerStorageFileId id = {entry->volume, entry->id_high, entry->id_low};
    if (player_storage_id_empty(&id)) return true;
    if ((walk->seen_count + 1u) * 2u > walk->seen_slots) {
        size_t slots = walk->seen_slots ? walk->seen_slots * 2u : 1024u;
        PlayerStorageFileId *grown = calloc(slots, sizeof(*grown));
        if (!grown) {
            walk->incomplete = true;
            return false;
        }
        for (size_t i = 0; i < walk->seen_slots; ++i) {
            if (player_storage_id_empty(&walk->seen[i])) continue;
            size_t slot = player_storage_id_slot(&walk->seen[i], slots);
            while (!player_storage_id_empty(&grown[slot])) slot = (slot + 1u) & (slots - 1u);
            grown[slot] = walk->seen[i];
        }
        free(walk->seen);
        walk->seen = grown;
        walk->seen_slots = slots;
    }
    for (size_t slot = player_storage_id_slot(&id, walk->seen_slots);;
         slot = (slot + 1u) & (walk->seen_slots - 1u)) {
        PlayerStorageFileId *seen = &walk->seen[slot];
        if (player_storage_id_empty(seen)) {
            *seen = id;
            walk->seen_count++;
            return true;
        }
        if (seen->volume == id.volume && seen->high == id.high && seen->low == id.low) return false;
    }
}

/* Sizes come from the listing itself: no call per file. */
static bool player_storage_entry(const NkDirSizedEntry *entry, void *context) {
    PlayerStorageWalk *walk = context;
    if (!walk->remaining || SDL_GetAtomicInt(walk->cancel) || SDL_GetTicks() >= walk->deadline) {
        walk->incomplete = true;
        return false;
    }
    walk->remaining--;
    if (entry->kind == NK_DIR_ENTRY_DIR) {
        size_t len = strlen(walk->path);
        int n = snprintf(walk->path + len, sizeof(walk->path) - len, "%c%s",
                         nk_platform_path_separator(), entry->name);
        if (n < 0 || (size_t)n >= sizeof(walk->path) - len) {
            walk->incomplete = true;
        } else {
            walk->depth++;
            if (walk->depth > 32 ||
                !nk_platform_list_dir_sized(walk->path, player_storage_entry,
                                            player_storage_skipped, walk))
                walk->incomplete = true;
            walk->depth--;
        }
        walk->path[len] = '\0';
    } else if (entry->kind == NK_DIR_ENTRY_LINK || player_storage_first_name(walk, entry)) {
        /* A link counts as itself and is never followed, so nothing it leads to
           is counted through it, inside the folder or outside it. */
        if (entry->bytes > UINT64_MAX - walk->bytes) walk->incomplete = true;
        else walk->bytes += entry->bytes;
    }
    return !walk->incomplete;
}

/* An absent cache is empty. A redirected root or an incomplete listing has
   no reliable total. */
static bool player_storage_add(PlayerStorageJob *job, const char *root, const char *folder,
                               uint64_t *bytes) {
    PlayerStorageWalk walk = {0};
    char resolved[NK_MAX_PATH];
    bool complete;
    if (!root[0] || SDL_GetAtomicInt(&job->cancel)) return false;
    int n = snprintf(walk.path, sizeof(walk.path), "%s%c%s", root,
                     nk_platform_path_separator(), folder);
    if (n < 0 || (size_t)n >= sizeof(walk.path)) return false;
    if (!nk_platform_path_missing(walk.path)) {
        if (!nk_platform_dir_exists(walk.path) ||
            !nk_platform_real_path(walk.path, resolved, sizeof(resolved)) ||
            strlen(resolved) != (size_t)n) return false;
        for (int i = 0; i < n; ++i)
            if (!nk_platform_path_chars_equal(walk.path[i], resolved[i])) return false;
        /* Stop on the first exhausted budget and discard the subtotal. The
           deadline is checked at each entry, not inside a filesystem call. */
        walk.remaining = 100000;
        walk.deadline = SDL_GetTicks() + 5000;
        walk.cancel = &job->cancel;
        complete = nk_platform_list_dir_sized(walk.path, player_storage_entry,
                                              player_storage_skipped, &walk) &&
                   !walk.incomplete;
        free(walk.seen);
        if (!complete) return false;
    }
    *bytes += walk.bytes;
    return true;
}

static void player_storage_measure(PlayerStorageJob *job, const char *root, const char *folder,
                                   char label[32]) {
    uint64_t bytes = 0;
    if (player_storage_add(job, root, folder, &bytes)) nk_cover_art_format_size(bytes, label, 32);
}

static bool player_storage_cancelled(void *context) {
    return SDL_GetAtomicInt((SDL_AtomicInt *)context) != 0;
}

static int SDLCALL player_storage_worker(void *context) {
    PlayerStorageJob *job = context;
    char data[NK_MAX_PATH], root[NK_MAX_PATH];
    player_ui_test_delay_storage_worker(&job->cancel);
    bool have_data = nk_platform_resolve_app_data_dir(data, sizeof(data)) &&
                     nk_platform_real_path(data, root, sizeof(root));
    if (job->covers && have_data)
        player_storage_measure(job, root, "cache/cover-art", job->cover_size);
    /* Clear and remove honour the runtime root. Covers always use the data folder. */
    if (job->build && job->runtime_root[0])
        have_data = nk_platform_real_path(job->runtime_root, root, sizeof(root));
    if (job->build && have_data) {
        player_storage_measure(job, root, "cache/shared-libraries", job->shared_size);
        /* The download, and what a ZIP with packed tools unpacked (#4266): Remove build tools
           removes both. */
        uint64_t tools = 0;
        if (player_storage_add(job, root, "prerequisites", &tools) &&
            player_storage_add(job, root, "tools", &tools)) {
            nk_cover_art_format_size(tools, job->tools_size, sizeof(job->tools_size));
        }
    }
    if (job->plan) {
        job->plan_measured = player_factory_delete_plan_measure(
            job->plan, player_storage_cancelled, &job->cancel, &job->plan_bytes,
            &job->plan_extra_bytes);
    }
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

/* Ends the measurement, for whoever deletes or moves the folders it lists: Windows refuses
   that for a folder being listed. The walk stops at its next entry; this waits up to wait_ms
   for it. False while the worker still runs. The sizes it was for are asked for again; the
   second reset question's are not known then (it measures again when it is opened again). */
static bool player_storage_stop(PlayerApp *app, PlayerStorageJob *job, uint32_t wait_ms) {
    if (!job->thread) return true;
    SDL_SetAtomicInt(&job->cancel, 1);
    for (uint64_t until = SDL_GetTicks() + wait_ms; !SDL_GetAtomicInt(&job->done);) {
        if (SDL_GetTicks() >= until) return false;
        SDL_Delay(1);
    }
    SDL_WaitThread(job->thread, NULL);
    job->thread = NULL;
    if (job->plan) {
        if (app->factory_delete_asked && !app->measure_factory_delete)
            app->factory_delete_size = PLAYER_FACTORY_DELETE_UNKNOWN;
        player_factory_delete_plan_free(job->plan);
        job->plan = NULL;
    }
    player_app_request_storage_sizes(app, job->build, job->covers);
    return true;
}

/* One worker, with requests coalesced separately for cover downloads,
   builds and the factory reset. A new request invalidates that part of an
   in-flight measurement. */
static void player_storage_tick(PlayerApp *app, PlayerStorageJob *job) {
    if (job->thread) {
        /* The question it was for is closed, or asked again. */
        if (job->plan && (!app->factory_delete_asked || app->measure_factory_delete))
            SDL_SetAtomicInt(&job->cancel, 1);
        if (!SDL_GetAtomicInt(&job->done)) return;
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
        if (job->plan && app->factory_delete_asked && !app->measure_factory_delete) {
            app->factory_delete_size = job->plan_measured ? PLAYER_FACTORY_DELETE_MEASURED
                                                          : PLAYER_FACTORY_DELETE_UNKNOWN;
            app->factory_delete_bytes = job->plan_bytes;
            app->factory_delete_extra_bytes = job->plan_extra_bytes;
        }
        player_factory_delete_plan_free(job->plan);
        job->plan = NULL;
        if (job->build && !app->measure_build_storage) {
            memcpy(app->shared_cache_size_label, job->shared_size, sizeof(job->shared_size));
            memcpy(app->tools_size_label, job->tools_size, sizeof(job->tools_size));
            app->build_storage_measuring = false;
        }
        if (job->covers && !app->measure_cover_storage) {
            memcpy(app->cover_art_cache_size_label, job->cover_size, sizeof(job->cover_size));
            app->cover_storage_measuring = false;
        }
    }
    bool reset_sizes = app->factory_delete_asked && app->measure_factory_delete;
    if (!reset_sizes &&
        (app->active_view != VIEW_BUILD_CACHE ||
         (!app->measure_build_storage && !app->measure_cover_storage))) return;
    memset(job, 0, sizeof(*job));
    if (reset_sizes) {
        app->measure_factory_delete = false;
        job->plan = player_app_factory_delete_plan(app);
        if (!job->plan) {
            app->factory_delete_size = PLAYER_FACTORY_DELETE_UNKNOWN;
            return;
        }
    } else {
        job->build = app->measure_build_storage;
        job->covers = app->measure_cover_storage;
        app->measure_build_storage = app->measure_cover_storage = false;
    }
    memcpy(job->runtime_root, app->runtime_root, sizeof(job->runtime_root));
    job->thread = SDL_CreateThread(player_storage_worker, "nakagawa-storage", job);
    if (!job->thread) {
        if (job->build) {
            app->shared_cache_size_label[0] = app->tools_size_label[0] = '\0';
            app->build_storage_measuring = false;
        }
        if (job->covers) {
            app->cover_art_cache_size_label[0] = '\0';
            app->cover_storage_measuring = false;
        }
        if (job->plan) {
            app->factory_delete_size = PLAYER_FACTORY_DELETE_UNKNOWN;
            player_factory_delete_plan_free(job->plan);
            job->plan = NULL;
        }
    }
}

/* ---- Opt-in cover art worker (cover_art.h, #2632) --------------------------
   Fetches missing Redump-matched box art off the UI thread so network latency
   or failures never stall the launcher or disc ICON0/PIC1 reads. */
#define PLAYER_COVER_ART_BATCH_MAX 16u

typedef struct {
    char disc_id[MAX_DISC_ID_LEN];
    char sha1[41];
    char crc32[9];
    bool had_picture;
    NkCoverArtOptions options;
    NkCoverArtStatus status;
} PlayerCoverArtWorkItem;

typedef struct PlayerCoverArtJob {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    uint64_t generation;
    PackageHttpOpen transport;
    PackageHttpOptions http;      /* its cancel ends a request that waits on the network */
    NkCoverArtCacheLock cache_lock;
    struct PlayerCoverArtJob *next_retired;
    char data_root[NK_MAX_PATH];
    char bundled_dat[NK_MAX_PATH];
    size_t count;
    PlayerCoverArtWorkItem items[PLAYER_COVER_ART_BATCH_MAX];
} PlayerCoverArtJob;

/* The UI thread never joins a batch that may still be inside the transport. Turning
   the setting off, Refresh and factory reset cancel the batch, which ends its request
   too (#5665), and move it to `retired`; a later frame joins it once it has finished,
   and only shutdown waits for one still running, for a bounded time. A cancelled
   batch checks its cancel flag again while it holds `cache_mutex`, just before it
   writes, so once the UI thread has cancelled it and then taken the mutex, that batch
   never writes into the cache.
   Its results are never applied. */
typedef struct {
    PlayerCoverArtJob *job;
    PlayerCoverArtJob *retired;
    SDL_Mutex *cache_mutex;
    bool client_asked;
} PlayerCoverArt;

/* Whether this device can download covers, asked once, before the page with the switch draws
   (#5663). The start asks only whether the build has a transport: on Linux the whole answer
   loads the system's libcurl, which no start does. A download that finds none says so too
   (player_cover_art_tick). */
static void player_cover_art_ask_client(PlayerApp *app, PlayerCoverArt *cover_art) {
    if (cover_art->client_asked || !app->cover_art_available ||
        app->active_view != VIEW_ONLINE_SETTINGS) {
        return;
    }
    cover_art->client_asked = true;
    app->cover_art_available = player_ui_test_cover_art_transport() != NULL
                                   ? !player_ui_test_cover_art_no_client()
                                   : package_builder_can_download();
    if (!app->cover_art_available) {
        player_dev_log_add(app, "covers", "no HTTPS client on this device: covers can't download");
    }
}

static void cover_art_cache_lock(void *context) {
    SDL_LockMutex((SDL_Mutex *)context);
}

static void cover_art_cache_unlock(void *context) {
    SDL_UnlockMutex((SDL_Mutex *)context);
}

static void cover_art_push_event(PlayerCoverArtJob *job) {
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    event.user.data1 = job;
    SDL_PushEvent(&event);
}

static bool cover_art_cancelled(void *userdata) {
    PlayerCoverArtJob *job = (PlayerCoverArtJob *)userdata;
    return !job || SDL_GetAtomicInt(&job->cancel) != 0 ||
           SDL_GetAtomicInt(&s_player_closing) != 0;
}

static void player_cover_art_job_free(PlayerCoverArtJob *job) {
    if (!job) return;
    package_http_cancel_destroy(job->http.cancel);
    free(job);
}

static int SDLCALL cover_art_thread_main(void *userdata) {
    PlayerCoverArtJob *job = (PlayerCoverArtJob *)userdata;
    NkDiscDat dat;
    NkDiscListSource source = NK_DISC_LIST_NONE;
    NkDiscExpandStatus dat_status;
    bool loaded;
    if (!job) return 1;
    memset(&dat, 0, sizeof(dat));
    /* An imported disc list is a file in the data folder: read under the cache lock, so a
       factory reset that cancelled this batch and then took the lock finds no file of its
       open (#5921). */
    job->cache_lock.lock(job->cache_lock.context);
    loaded = !cover_art_cancelled(job) &&
             nk_disc_dat_load_active(job->data_root,
                                     job->bundled_dat[0] ? job->bundled_dat : NULL,
                                     &dat, &source, &dat_status);
    job->cache_lock.unlock(job->cache_lock.context);
    for (size_t i = 0u; i < job->count; i++) {
        if (cover_art_cancelled(job)) {
            job->items[i].status = NK_COVER_ART_CANCELLED;
            continue;
        }
        if (!loaded) {
            job->items[i].status = NK_COVER_ART_NO_MATCH;
            continue;
        }
        NkCoverArtSource art_source = NK_COVER_ART_SOURCE_NONE;
        job->items[i].status = nk_cover_art_fetch_for_disc(
            job->transport, &job->http, &dat, job->data_root,
            job->items[i].disc_id, job->items[i].sha1, job->items[i].crc32,
            &job->items[i].options, cover_art_cancelled, job, &job->cache_lock, &art_source);
    }
    if (loaded) nk_disc_dat_free(&dat);
    if (player_worker_ends_alone(&job->done)) {
        player_cover_art_job_free(job);
        return 0;
    }
    /* Nobody waits for the event once the player closes, and SDL may be gone by then. */
    if (SDL_GetAtomicInt(&s_player_closing) == 0) cover_art_push_event(job);
    return 0;
}

/* Cancels the running batch and hands it to `retired` without waiting for it. */
static void player_cover_art_retire(PlayerCoverArt *cover_art) {
    PlayerCoverArtJob *job;
    if (!cover_art || !cover_art->job) return;
    job = cover_art->job;
    cover_art->job = NULL;
    /* The flag first: the worker asks it why its request ended. */
    SDL_SetAtomicInt(&job->cancel, 1);
    package_http_cancel(job->http.cancel);
    job->next_retired = cover_art->retired;
    cover_art->retired = job;
}

/* Joins the retired batches whose worker has finished; the rest stay for a later
   frame. A finished worker has only its return left, so the join is immediate. */
static void player_cover_art_reap(PlayerCoverArt *cover_art) {
    PlayerCoverArtJob **link;
    if (!cover_art) return;
    link = &cover_art->retired;
    while (*link) {
        PlayerCoverArtJob *job = *link;
        if (SDL_GetAtomicInt(&job->done) == 0) {
            link = &job->next_retired;
            continue;
        }
        *link = job->next_retired;
        if (job->thread) SDL_WaitThread(job->thread, NULL);
        player_cover_art_job_free(job);
    }
}

/* Shutdown: cancels every batch, which ends its request, and joins it. Only a name lookup
   in the system's resolver can outlast a cancel; past PLAYER_COVER_ART_CLOSE_MS the batch is
   left to its worker, as the update's is, with the mutex it still uses. It writes nothing any
   more: it is cancelled. */
#define PLAYER_COVER_ART_CLOSE_MS 2000u
static void player_cover_art_shutdown(PlayerCoverArt *cover_art) {
    const uint64_t deadline = SDL_GetTicks() + PLAYER_COVER_ART_CLOSE_MS;
    bool left_running = false;
    if (!cover_art) return;
    player_cover_art_retire(cover_art);
    while (cover_art->retired) {
        PlayerCoverArtJob *job = cover_art->retired;
        cover_art->retired = job->next_retired;
        while (SDL_GetAtomicInt(&job->done) == 0 && SDL_GetTicks() < deadline) SDL_Delay(5);
        if (player_worker_left(job->thread, &job->done)) {
            left_running = true;
            continue;
        }
        player_cover_art_job_free(job);
    }
    if (cover_art->cache_mutex && !left_running) {
        SDL_DestroyMutex(cover_art->cache_mutex);
        cover_art->cache_mutex = NULL;
    }
}

/* Without blocking: true when the cache may be deleted now, with the cache
   mutex held until player_cover_art_unlock_cache. Every batch has to be retired
   (cancelled) first; false means a cancelled batch is still writing its last
   PNG, and the caller tries again on a later frame. */
static bool player_cover_art_try_lock_cache(PlayerCoverArt *cover_art) {
    if (!cover_art || cover_art->job) return false;
    return !cover_art->cache_mutex || SDL_TryLockMutex(cover_art->cache_mutex);
}

static void player_cover_art_unlock_cache(PlayerCoverArt *cover_art) {
    if (cover_art && cover_art->cache_mutex) SDL_UnlockMutex(cover_art->cache_mutex);
}

/* Ends a download under way; its discs are looked at again when downloads are back on. */
static void player_cover_art_stop(PlayerApp *app, PlayerCoverArt *cover_art) {
    if (!cover_art->job) return;
    player_cover_art_retire(cover_art);
    for (int g = 0; g < app->game_count; g++) {
        if (app->cover_art_state[g] == PLAYER_COVER_FETCHING) {
            app->cover_art_state[g] = PLAYER_COVER_UNCHECKED;
        }
    }
}

static void player_cover_art_tick(PlayerApp *app, PlayerCoverArt *cover_art, PlayerUiNk *next_ui) {
    if (!app || !cover_art) return;
    player_cover_art_reap(cover_art);
    if (!app->settings.download_cover_art) {
        app->cover_art_refresh.active = false;
        player_cover_art_stop(app, cover_art);
        return;
    }
    /* Performance mode ends a download under way, and a refresh with it; covers already here
       are still found below. */
    const bool downloads = player_app_cover_downloads_on(app);
    if (!downloads) {
        app->cover_art_refresh.active = false;
        player_cover_art_stop(app, cover_art);
    }
    for (int g = 0; downloads && g < app->game_count; g++) {
        if (app->cover_art_state[g] == PLAYER_COVER_HELD) app->cover_art_state[g] = PLAYER_COVER_UNCHECKED;
    }

    if (cover_art->job && SDL_GetAtomicInt(&cover_art->job->done) != 0) {
        PlayerCoverArtJob *job = cover_art->job;
        bool downloaded_any = false;
        bool replaced_any = false;
        if (job->thread) {
            SDL_WaitThread(job->thread, NULL);
            job->thread = NULL;
        }
        if (job->generation == app->cover_art_generation) {
            for (size_t i = 0u; i < job->count; i++) {
                const PlayerCoverArtWorkItem *item = &job->items[i];
                if (item->status == NK_COVER_ART_OK) {
                    downloaded_any = true;
                    if (item->had_picture) replaced_any = true;
                }
                player_app_cover_art_result(app, item->sha1, item->status, item->had_picture);
            }
            if (downloaded_any) player_app_request_storage_sizes(app, false, true);
            /* A replaced cover has the same path: the library reads it again. */
            if (replaced_any) player_ui_nk_invalidate_cover_art(next_ui);
        }
        player_cover_art_job_free(job);
        cover_art->job = NULL;
    }

    if (cover_art->job) return;

    /* No file system work unless an eligible disc is still unchecked: a disc
       already known to have no art this session settles without a request. */
    bool any_unchecked = false;
    for (int g = 0; g < app->game_count; g++) {
        const GameRecord *game = &app->games[g];
        if (!player_app_cover_art_eligible(app, g)) continue;
        if (player_app_cover_art_refresh_due(app, game->content_sha1)) {
            any_unchecked = true;
            continue;
        }
        if (app->cover_art_state[g] != PLAYER_COVER_UNCHECKED) continue;
        if (nk_cover_art_misses_contains(&app->cover_art_misses, game->content_sha1)) {
            app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;
            continue;
        }
        any_unchecked = true;
    }
    if (!any_unchecked) {
        player_app_finish_cover_art_refresh(app);
        return;
    }

    /* Check the local cache once per disc and gather missing covers. */
    char data_root[NK_MAX_PATH];
    if (!nk_platform_get_app_data_dir(data_root, sizeof(data_root))) {
        /* No cache folder: settle these discs until the next library sync rather
           than retrying every frame. */
        for (int g = 0; g < app->game_count; g++) {
            if (player_app_cover_art_eligible(app, g) &&
                app->cover_art_state[g] == PLAYER_COVER_UNCHECKED) {
                app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;
            }
        }
        app->cover_art_refresh.failed++;
        player_app_finish_cover_art_refresh(app);
        return;
    }

    PlayerCoverArtJob *batch = NULL;
    for (int g = 0; g < app->game_count; g++) {
        const GameRecord *game = &app->games[g];
        if (!player_app_cover_art_eligible(app, g)) continue;
        /* A refresh asks for every cover again and keeps showing the ones there. */
        const bool refresh = player_app_cover_art_refresh_due(app, game->content_sha1);
        if (app->cover_art_state[g] != PLAYER_COVER_UNCHECKED && !refresh) continue;
        bool there;
        NkCoverArtOptions options = {0};
        bool ask = nk_cover_art_needs_download(data_root, game->content_sha1, refresh, &options, &there);
        if (there) app->cover_art_state[g] = PLAYER_COVER_CACHED;
        else if (!ask) app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;
        if (!ask || (there && !app->cover_art_available)) continue;
        if (!app->cover_art_available) {
            /* Where covers can't download, no request is made and no worker starts (#5663). */
            app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;
            continue;
        }
        if (!downloads) {
            if (!there) app->cover_art_state[g] = PLAYER_COVER_HELD;
            continue;
        }
        if (!batch) {
            batch = (PlayerCoverArtJob *)calloc(1u, sizeof(*batch));
            if (!batch) return;
            batch->generation = app->cover_art_generation;
            batch->transport = player_ui_test_cover_art_transport();
            batch->http.user_agent = NK_COVER_ART_USER_AGENT;
            snprintf(batch->data_root, sizeof(batch->data_root), "%s", data_root);
            const char *base = SDL_GetBasePath();
            if (!base || !nk_disc_bundled_dat_path(base, batch->bundled_dat,
                                                   sizeof(batch->bundled_dat))) {
                batch->bundled_dat[0] = '\0';
            }
        }
        bool seen = false;
        for (size_t k = 0u; k < batch->count; k++) {
            if (strcmp(batch->items[k].sha1, game->content_sha1) == 0) {
                seen = true;
                break;
            }
        }
        if (!there) app->cover_art_state[g] = PLAYER_COVER_FETCHING;
        if (!seen && batch->count < PLAYER_COVER_ART_BATCH_MAX) {
            PlayerCoverArtWorkItem *slot = &batch->items[batch->count++];
            snprintf(slot->disc_id, sizeof(slot->disc_id), "%s", game->disc_id);
            snprintf(slot->sha1, sizeof(slot->sha1), "%s", game->content_sha1);
            snprintf(slot->crc32, sizeof(slot->crc32), "%s", game->content_crc32);
            slot->had_picture = there;
            slot->options = options;
        } else if (!seen) {
            app->cover_art_state[g] = PLAYER_COVER_UNCHECKED;
        }
    }

    if (!batch) {
        player_app_finish_cover_art_refresh(app);
        return;
    }
    if (batch->count == 0u) {
        player_cover_art_job_free(batch);
        return;
    }
    if (!cover_art->cache_mutex) cover_art->cache_mutex = SDL_CreateMutex();
    batch->http.cancel = package_http_cancel_create();
    if (cover_art->cache_mutex && batch->http.cancel) {
        batch->cache_lock.lock = cover_art_cache_lock;
        batch->cache_lock.unlock = cover_art_cache_unlock;
        batch->cache_lock.context = cover_art->cache_mutex;
        batch->thread = SDL_CreateThread(cover_art_thread_main, "nakagawa-cover-art", batch);
    }
    if (!batch->thread) {
        /* No mutex or no thread: settle these discs until the next library sync, and a
           refresh for good. */
        for (size_t i = 0u; app->cover_art_refresh.active && i < batch->count; i++) {
            player_app_cover_art_result(app, batch->items[i].sha1, NK_COVER_ART_IO_ERROR,
                                        batch->items[i].had_picture);
        }
        for (int g = 0; g < app->game_count; g++) {
            if (app->cover_art_state[g] == PLAYER_COVER_FETCHING) {
                app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;
            }
        }
        player_cover_art_job_free(batch);
        return;
    }
    cover_art->job = batch;
}

/* ---- Opt-in Steam artwork worker (steam_art.h, #2810) ----------------------
   One request at a time, each from one press on the Find artwork page. The worker owns its task
   and never touches the app; it and the UI each hold a reference, so closing the player or the
   page never waits for the network (as About news does). */
typedef struct {
    SDL_AtomicInt refs;
    SDL_AtomicInt done;
    SDL_AtomicInt cancelled;
    PackageHttpCancel *http_cancel;
    NkSteamArtGet get;
    NkSteamArtTask task;
} PlayerSteamArtJob;

static void player_steam_art_release(PlayerSteamArtJob *job) {
    if (SDL_AtomicDecRef(&job->refs)) {
        nk_steam_art_task_clear(&job->task);
        package_http_cancel_destroy(job->http_cancel);
        free(job);
    }
}

static bool player_steam_art_cancelled(void *context) {
    return SDL_GetAtomicInt(&((PlayerSteamArtJob *)context)->cancelled) != 0;
}

static int SDLCALL player_steam_art_thread(void *context) {
    PlayerSteamArtJob *job = (PlayerSteamArtJob *)context;
    PackageHttpOptions options = {NK_STEAM_ART_USER_AGENT, job->http_cancel};
    SDL_Event event;
    nk_steam_art_task_run(&job->task, job->get, &options, player_steam_art_cancelled, job);
    SDL_SetAtomicInt(&job->done, 1);
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_USER;
    SDL_PushEvent(&event);
    player_steam_art_release(job);
    return 0;
}

static void player_steam_art_cancel(PlayerSteamArtJob *job) {
    if (!job || SDL_GetAtomicInt(&job->cancelled) != 0) return;
    SDL_SetAtomicInt(&job->cancelled, 1);
    package_http_cancel(job->http_cancel);
}

/* Between frames: takes a finished answer, cancels one no longer wanted, and starts the next.
   Nothing starts with the switch off or without a key (nk_steam_art_page_take). */
static void player_steam_art_tick(PlayerApp *app, PlayerSteamArtJob **slot, const char *key) {
    NkSteamArtPage *page = &app->steam_art;
    PlayerSteamArtJob *job = *slot;
    if (job && SDL_GetAtomicInt(&job->done) != 0) {
        /* A name and a step for the log: no text searched for, no address, no key. */
        player_dev_log_add(app, "steam", "artwork request %u: %s", (unsigned)job->task.work,
                           nk_steam_art_status_name(job->task.status));
        nk_steam_art_page_finish(page, &job->task);
        player_steam_art_release(job);
        *slot = job = NULL;
    }
    if (job && page->cancel) player_steam_art_cancel(job);
    nk_steam_art_page_tidy(page);
    if (job || page->wanted == NK_STEAM_ART_WORK_NONE) return;
    job = (PlayerSteamArtJob *)calloc(1u, sizeof(*job));
    if (!job) {
        page->wanted = NK_STEAM_ART_WORK_NONE;
        page->status = NK_STEAM_ART_NO_MEMORY;
        return;
    }
    SDL_SetAtomicInt(&job->refs, 2);
    if (nk_steam_art_page_take(page, app->settings.steam_artwork, key, &job->task)) {
        SDL_Thread *thread = NULL;
        job->get = player_ui_test_steam_art_get();
        if (!job->get) {
            job->http_cancel = package_http_cancel_create();
            if (job->http_cancel) job->get = nk_steam_art_native_get;
        }
        if (job->get) thread = SDL_CreateThread(player_steam_art_thread, "nakagawa-steam-art", job);
        if (thread) {
            SDL_DetachThread(thread);
            *slot = job;
            return;
        }
        job->task.status = NK_STEAM_ART_NO_MEMORY;
        nk_steam_art_page_finish(page, &job->task);
    }
    /* No thread: both references are this one's. */
    SDL_SetAtomicInt(&job->refs, 1);
    player_steam_art_release(job);
}

static void player_steam_art_shutdown(PlayerApp *app, PlayerSteamArtJob **slot) {
    if (*slot) {
        player_steam_art_cancel(*slot);
        player_steam_art_release(*slot);
        *slot = NULL;
    }
    nk_steam_art_page_close(&app->steam_art);
    nk_steam_art_page_tidy(&app->steam_art);
}

static void destroy_staging_job(PlayerStagingJob **job_slot) {
    if (!job_slot || !*job_slot) return;
    PlayerStagingJob *job = *job_slot;
    request_staging_cancel(job);
    if (job->thread) {
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    if (job->mutex) SDL_DestroyMutex(job->mutex);
    free(job);
    *job_slot = NULL;
}

/* Console progress for the synchronous routes: one line per whole-percent
 * step, so a long disc shows it is moving without flooding the log. */
/* --prepare (a launcher's headless setup step, such as RecompLauncher's prepare): progress goes
 * to stdout as `progress <0..1> <text>` lines, the form such a launcher shows under its step.
 * Staging takes the first fifth of the bar and the package build the rest. */
static bool s_player_prepare_active;

static void player_prepare_progress(float fraction, const char *text) {
    if (fraction < 0.0f) fraction = 0.0f;
    if (fraction > 1.0f) fraction = 1.0f;
    printf("progress %.3f %s\n", (double)fraction, text && text[0] ? text : "Working");
    fflush(stdout);
}

static void staging_console_progress(const char *current_path, int percent,
                                     size_t files_extracted, size_t total_files,
                                     void *userdata) {
    (void)current_path;
    int *last_percent = (int *)userdata;
    if (!last_percent || percent <= *last_percent) return;
    *last_percent = percent;
    printf("[PLAYER] STAGING_PROGRESS percent=%d files=%zu/%zu\n", percent,
           files_extracted, total_files);
    if (s_player_prepare_active) {
        player_prepare_progress(0.02f + 0.18f * (float)percent / 100.0f,
                                "Setting up the game's files");
    }
    fflush(stdout);
}

/* Console progress for a PSN package given as --iso: one line per ten percent. */
static void disc_console_progress(uint64_t done_bytes, uint64_t total_bytes, void *userdata) {
    int *last_percent = (int *)userdata;
    int percent = total_bytes ? (int)((done_bytes * 100u) / total_bytes) : 0;
    if (!last_percent || percent / 10 <= *last_percent / 10) return;
    *last_percent = percent;
    printf("[PLAYER] DISC_EXPAND_PROGRESS percent=%d\n", percent);
    fflush(stdout);
}

static void psn_console_progress(uint64_t done_bytes, uint64_t total_bytes, void *userdata) {
    int *last_percent = (int *)userdata;
    int percent = total_bytes ? (int)((done_bytes * 100u) / total_bytes) : 0;
    if (!last_percent || percent / 10 <= *last_percent / 10) return;
    *last_percent = percent;
    printf("[PLAYER] PSN_CONVERT_PROGRESS percent=%d\n", percent);
    fflush(stdout);
}

/* Stage the inspected game synchronously through the same transaction the
 * wizard's worker runs, then save it to the library the same way. Used by
 * `--stage-only` and by `--launch-now` when the game's files are not in place
 * yet. Returns 0 on success or the process exit code to report. */
static int player_stage_inspected_title(PlayerApp *app) {
    if (!app || !app->inspecting_game.iso_path[0] ||
        !app->inspecting_game.disc_id[0]) {
        fprintf(stderr, "[PLAYER] Staging needs a supported --iso=<path>.\n");
        return 2;
    }
    PlayerStagePlan *plan = (PlayerStagePlan *)calloc(1, sizeof(*plan));
    if (!plan) {
        fprintf(stderr, "[PLAYER] Not enough memory to set up this game's files.\n");
        return 3;
    }
    if (!player_app_build_stage_plan(app, &app->inspecting_game, plan)) {
        free(plan);
        player_app_wizard_finish_extraction(app, NK_ERROR_UNSUPPORTED_TITLE,
                                            PLAYER_STAGE_PROFILE_UNAVAILABLE);
        fprintf(stderr, "[PLAYER] %s\n", PLAYER_STAGE_PROFILE_UNAVAILABLE);
        printf("[PLAYER] STAGING_RESULT status=FAIL disc_id=%s\n",
               app->inspecting_game.disc_id);
        return 3;
    }

    printf("[PLAYER] Setting up the game's files for %s. A large disc can take a few minutes.\n",
           app->inspecting_game.disc_id);
    fflush(stdout);
    int last_percent = -1;
    PlayerStageCallbacks callbacks = { NULL, staging_console_progress, &last_percent };
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome = PLAYER_STAGE_TITLE_STAGED;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    NkResult result = player_stage_title(&plan->request, &callbacks, &summary,
                                         &outcome, prepared_root, sizeof(prepared_root),
                                         message, sizeof(message));
    free(plan);
    if (result != NK_OK) {
        player_app_wizard_finish_extraction(app, result, message);
        fprintf(stderr, "[PLAYER] %s\n", message);
        printf("[PLAYER] STAGING_RESULT status=FAIL disc_id=%s result=%d\n",
               app->inspecting_game.disc_id, (int)result);
        /* 9: another run holds this title's staging, or a file takes its folder
           name; 4: staging itself failed. */
        return result == NK_ERROR_ALREADY_EXISTS ? 9 : 4;
    }
    if (!player_take_staged_title(app, prepared_root, &summary)) {
        fprintf(stderr, "[PLAYER] The game's folder path is too long for the library record.\n");
        return 6;
    }

    char data_reason[1024] = "";
    NkLaunchDataRootStatus data_status = player_app_game_data_root_status(
        app, &app->inspecting_game, NULL, 0, data_reason, sizeof(data_reason));
    bool data_ready = data_status == NK_LAUNCH_DATA_ROOT_READY ||
                      data_status == NK_LAUNCH_DATA_ROOT_NOT_REQUIRED;
    app->inspecting_game.is_prepared =
        data_ready &&
        player_app_validate_runtime_package(app, &app->inspecting_game,
                                            NULL, NULL, 0) == NK_RUNTIME_PACKAGE_OK;
    app->inspecting_game.status = app->inspecting_game.is_prepared
        ? NK_STATUS_PREPARED : NK_STATUS_SUPPORTED_PREPARATION;

    if (!player_app_register_staged_game(app, outcome)) {
        player_app_wizard_finish_extraction(
            app, NK_ERROR_IO,
            "The game's files are in place, but the game could not be saved to the library.");
        fprintf(stderr, "[PLAYER] The game's files are in place, but the game could not be "
                "saved to the library. Check that Nakagawa's data folder is writable, then "
                "run this again; the files will be reused.\n");
        return 7;
    }
    printf("[PLAYER] STAGED_ROOT %s\n", prepared_root);
    if (!data_ready) {
        fprintf(stderr, "[PLAYER] %s\n", data_reason[0] ? data_reason :
                "This game's data folder could not be checked.");
        printf("[PLAYER] STAGING_RESULT status=INCOMPLETE view=PLAYER_VIEW_READY_LIBRARY "
               "disc_id=%s reused=%d assets=%u audio=%u visual=%u layout=%u "
               "runtime=not-ready data_root=missing\n",
               app->inspecting_game.disc_id, outcome == PLAYER_STAGE_TITLE_REUSED,
               (unsigned)summary.extracted_asset_count,
               (unsigned)summary.extracted_audio_count,
               (unsigned)summary.extracted_visual_count,
               (unsigned)summary.extracted_layout_count);
        return 8;
    }
    player_app_wizard_finish_extraction(app, NK_OK, message);
    if (message[0]) printf("[PLAYER] %s\n", message);
    printf("[PLAYER] STAGING_RESULT status=PASS view=PLAYER_VIEW_READY_LIBRARY "
           "disc_id=%s reused=%d assets=%u audio=%u visual=%u layout=%u runtime=%s\n",
           app->inspecting_game.disc_id, outcome == PLAYER_STAGE_TITLE_REUSED,
           (unsigned)summary.extracted_asset_count,
           (unsigned)summary.extracted_audio_count,
           (unsigned)summary.extracted_visual_count,
           (unsigned)summary.extracted_layout_count,
           app->inspecting_game.is_prepared ? "ready" : "not-ready");
    return 0;
}

/* --launch-now stands in for PLAY NOW, so a disc whose files are not in place
 * yet is set up first through the same staging transaction. A disc already in
 * the library keeps its staged files: re-adding it merges the earlier record,
 * and a complete staged tree is reused rather than extracted again. */
static int player_stage_for_launch_now(PlayerApp *app) {
    /* The same image's record, not another image with its disc ID. */
    const GameRecord *existing = nk_library_find_replaced(&app->library, &app->inspecting_game);
    if (existing) {
        (void)player_merge_readded_game(existing, &app->inspecting_game);
    }
    NkLaunchDataRootStatus status = player_app_game_data_root_status(
        app, &app->inspecting_game, NULL, 0, NULL, 0);
    if (status != NK_LAUNCH_DATA_ROOT_MISSING) return 0;
    return player_stage_inspected_title(app);
}

/* Where a package build stands, from 0 to 1: its stage, and within the compile stage the
   parts compiled. */
static float player_prepare_build_fraction(const PackageBuildSession *session) {
    switch (session->current_stage) {
    case PACKAGE_BUILD_STAGE_PREFLIGHT: return 0.02f;
    case PACKAGE_BUILD_STAGE_EXTRACT: return 0.06f;
    case PACKAGE_BUILD_STAGE_COMPILE: {
        float parts = package_builder_compile_fraction(session);
        return 0.10f + 0.80f * (parts < 0.0f ? 0.0f : parts);
    }
    case PACKAGE_BUILD_STAGE_PACKAGE: return 0.92f;
    case PACKAGE_BUILD_STAGE_COMPLETE: return 0.99f;
    default: return 0.0f;
    }
}

/* How often a long build says it is still going (a launcher may stop a step that prints
   nothing for a long time). */
#define PLAYER_PREPARE_HEARTBEAT_MS 30000u

/* The tools of a ZIP that holds them packed (#4266), for a run without a window: unpacked on this
   thread before the first build, with a line a second and *fraction moved on. False, the reason
   printed, when that fails. */
typedef struct {
    float base;
    float span;
    uint64_t last_line_ms;
} PlayerPrepareUnpack;

static bool player_prepare_unpack_progress(void *context, uint64_t done, uint64_t total) {
    PlayerPrepareUnpack *unpack = (PlayerPrepareUnpack *)context;
    uint64_t now = SDL_GetTicks();
    if (now - unpack->last_line_ms >= 1000u) {
        unpack->last_line_ms = now;
        player_prepare_progress(unpack->base + unpack->span *
                                    (total ? (float)((double)done / (double)total) : 0.0f),
                                NK_UI_STR(PREREQ_UNPACKING));
    }
    return true;
}

static bool player_prepare_unpack(PlayerApp *app, float *fraction, float span) {
    PlayerPrepareUnpack unpack = {*fraction, span, 0u};
    char data_root[NK_MAX_PATH];
    char root[NK_MAX_PATH];
    char code[48];
    char message[512];
    /* What else can be wrong, the build's own start says. */
    if (!player_app_data_root(app, data_root, sizeof(data_root)) ||
        package_builder_tools_root(app->install_root, data_root, root, sizeof(root), NULL, 0u) !=
            PACKAGE_UNPACK_NEEDED) return true;
    if (package_builder_unpack_tools(app->install_root, data_root, player_prepare_unpack_progress,
                                     &unpack, code, sizeof(code), message, sizeof(message)) !=
        PACKAGE_UNPACK_DONE) {
        fprintf(stderr, "[PLAYER] %s\n", message);
        return false;
    }
    /* When a file is gone again by then, the build's own start says so instead of asking for more. */
    app->prerequisites.unpacked = true;
    *fraction += span;
    return true;
}

/* One package of --prepare: the one app->games[index] selects now (its authentic package, or
 * the Ace build its enhancement_package_id names), built through the same session as BUILD
 * PACKAGE while this thread waits for its child, and counted only once it validates. A package
 * that validates and is not from an older Nakagawa is kept, reported as `built` (the
 * "Already built: ..." line docs/SETUP.md names). Its progress fills [base, base + span] of the
 * bar. Returns 0 or the exit code. */
static int player_prepare_build_package(PlayerApp *app, int index, bool outdated, float base,
                                        float span, const char *what,
                                        const char *built) {
    const GameRecord *game = &app->games[index];
    char reason[1024] = "";
    char line[160];
    if (player_app_validate_runtime_package(app, game, NULL, reason, sizeof(reason)) ==
            NK_RUNTIME_PACKAGE_OK && !outdated) {
        printf("[PLAYER] PREPARE_PACKAGE status=PASS disc_id=%s variant=%s build=reused\n",
               game->disc_id, game->enhancement_package_id[0] ? game->enhancement_package_id
                                                              : "authentic");
        player_prepare_progress(base + span, built);
        return 0;
    }

    /* Up to where the build's own first stage puts the bar (player_prepare_build_fraction). */
    float last_fraction = base;
    if (!player_prepare_unpack(app, &last_fraction, span * 0.02f)) {
        printf("[PLAYER] PREPARE_RESULT status=FAIL disc_id=%s stage=tools\n", game->disc_id);
        return 3;
    }
    snprintf(line, sizeof(line), "Building %s for this device. This can take a while.", what);
    player_prepare_progress(last_fraction, line);
    bool started = player_app_start_package_build(app, index);
    while (app->build_session.checking_disc) {
        player_app_build_disc_check_run(app);   /* no window to keep drawing */
        started = app->build_session.is_building || app->active_view != VIEW_ERROR;
    }
    if (!started) {
        fprintf(stderr, "[PLAYER] The build did not start: %s\n",
                app->last_error.message[0] ? app->last_error.message
                                           : "no reason was given.");
        if (app->last_error.details[0]) fprintf(stderr, "%s\n", app->last_error.details);
        printf("[PLAYER] PREPARE_RESULT status=FAIL disc_id=%s stage=start\n", game->disc_id);
        return 4;
    }
    if (!app->build_session.is_building) {
        /* The consent card for the build tools download is up: only a person may agree. */
        fprintf(stderr, "[PLAYER] Building needs Python, GCC and make, and this copy of Nakagawa "
                "has none it may use without asking first. Use the release ZIP, which carries "
                "them in its prereqs folder, or open Nakagawa Recomp once and accept the build "
                "tools download from a game's page; then set up again.\n");
        printf("[PLAYER] PREPARE_RESULT status=FAIL disc_id=%s stage=tools\n", game->disc_id);
        return 3;
    }

    player_app_update_build_awake(app);
    char last_message[sizeof(app->build_session.current_message)] = "";
    uint64_t last_line_ms = SDL_GetTicks();
    while (app->build_session.is_building) {
        SDL_Delay(200);
        uint64_t now = SDL_GetTicks();
        player_app_poll_package_build(app, now);
        if (app->build_session.is_building) player_app_update_build_awake(app);
        const PackageBuildSession *session = &app->build_session;
        float fraction = base + span * player_prepare_build_fraction(session);
        if (fraction < last_fraction) fraction = last_fraction; /* a failed stage reads 0 */
        bool changed = strcmp(session->current_message, last_message) != 0 ||
                       fraction >= last_fraction + 0.01f;
        if (changed || now - last_line_ms >= PLAYER_PREPARE_HEARTBEAT_MS) {
            player_prepare_progress(fraction, session->current_message[0]
                                                  ? session->current_message : line);
            snprintf(last_message, sizeof(last_message), "%s", session->current_message);
            last_fraction = fraction;
            last_line_ms = now;
        }
    }

    const PackageBuildSession *session = &app->build_session;
    if (session->is_failed || session->is_cancelled || !session->is_complete) {
        const size_t reason_length = strlen(session->failure_boundary);
        fprintf(stderr, "[PLAYER] The build stopped%s%s%s Its log: %s\n",
                reason_length ? ": " : "", session->failure_boundary,
                reason_length && session->failure_boundary[reason_length - 1u] == '.' ? "" : ".",
                session->log_file_path[0] ? session->log_file_path : "(none)");
        printf("[PLAYER] PREPARE_RESULT status=FAIL disc_id=%s stage=%s exit=%d\n",
               game->disc_id, session->current_stage_name[0] ? session->current_stage_name
                                                             : "build",
               session->exit_code);
        return 4;
    }
    /* The build may have bound the executable this entry was saved without. */
    (void)player_app_adopt_profile_executable(app, index);
    game = &app->games[index];
    reason[0] = '\0';
    if (player_app_validate_runtime_package(app, game, NULL, reason, sizeof(reason)) !=
        NK_RUNTIME_PACKAGE_OK) {
        fprintf(stderr, "[PLAYER] The build finished, but its package does not check out: %s\n",
                reason[0] ? reason : "no reason was given.");
        printf("[PLAYER] PREPARE_RESULT status=FAIL disc_id=%s stage=validate\n", game->disc_id);
        return 4;
    }
    printf("[PLAYER] PREPARE_PACKAGE status=PASS disc_id=%s variant=%s build=new\n",
           game->disc_id, game->enhancement_package_id[0] ? game->enhancement_package_id
                                                          : "authentic");
    return 0;
}

/* --prepare, after staging. The authentic package is always built: it is the file a launcher
 * checks to know the game is set up (packages/<disc ID>/package.json). When the settings play
 * the game as Ace, its Ace build follows, so Play finds the package it starts. The build never
 * asks anything: one that would need the tool download's consent card stops with code 3. */
static int player_prepare_build(PlayerApp *app) {
    int index = player_app_find_added_game(app, &app->inspecting_game);
    if (index < 0) {
        fprintf(stderr, "[PLAYER] Disc %s is not in the library after setting it up. Run the "
                "setup again; the files will be reused.\n", app->inspecting_game.disc_id);
        return 7;
    }
    /* What the settings select (player_app_select_package_variant), kept for the second build. */
    player_app_refresh_title_enhancements(app);
    GameRecord *game = &app->games[index];
    char selected[sizeof(game->enhancement_package_id)];
    snprintf(selected, sizeof(selected), "%s", game->enhancement_package_id);
    const bool selected_hook_only = game->enhancement_hook_only;
    const float authentic_span = selected[0] ? 0.40f : 0.80f;

    game->enhancement_package_id[0] = '\0';
    game->enhancement_hook_only = false;
    /* Each of the two packages is kept or built again on its own age (#4325). */
    bool outdated = player_app_selected_package_outdated(app, game);
    int code = player_prepare_build_package(app, index, outdated, 0.20f, authentic_span,
                                            "the game", "Already built: the game");
    if (code == 0 && selected[0]) {
        game = &app->games[index];
        snprintf(game->enhancement_package_id, sizeof(game->enhancement_package_id), "%s",
                 selected);
        game->enhancement_hook_only = selected_hook_only;
        outdated = player_app_selected_package_outdated(app, game);
        code = player_prepare_build_package(app, index, outdated, 0.20f + authentic_span, 0.40f,
                                            "its Ace build", "Already built: its Ace build");
    }
    player_app_end_build_awake(app);
    if (code != 0) return code;
    printf("[PLAYER] PREPARE_RESULT status=PASS disc_id=%s\n", app->games[index].disc_id);
    player_prepare_progress(1.0f, "Ready to play");
    return 0;
}

/* Bound on one headless --launch-index run. A guest that reaches its own exit
   ends the run sooner; this only caps a run that would otherwise wait forever. */
#define NK_HEADLESS_LAUNCH_TIMEOUT_MS 120000
#define NK_HEADLESS_ACCEPTANCE_TIMEOUT_MS 900000
#define NK_HEADLESS_ACCEPTANCE_MAX_PRESENTED_FRAMES 1000000u
#define NK_HEADLESS_ACCEPTANCE_MAX_TIMEOUT_MS 3600000u

static bool player_parse_positive_u32(const char *text, uint32_t maximum,
                                      uint32_t *out_value) {
    if (!text || !text[0] || !out_value) return false;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (end == text || !end || *end || value == 0ul || value > maximum) {
        return false;
    }
    *out_value = (uint32_t)value;
    return true;
}

/* A whole number from 0 to INT_MAX, all of the text: --launch-index=abc or an empty
   value is refused, never read as entry 0. */
static bool player_parse_index(const char *text, int *out_value) {
    if (!text || !text[0] || !out_value || text[0] < '0' || text[0] > '9') return false;
    char *end = NULL;
    /* An overflow reads as ULONG_MAX, which is above INT_MAX too. */
    unsigned long value = strtoul(text, &end, 10);
    if (end == text || !end || *end || value > (unsigned long)INT_MAX) {
        return false;
    }
    *out_value = (int)value;
    return true;
}

/* The largest --width or --height a capture or a test window takes. */
#define PLAYER_MAX_OVERRIDE_DIMENSION 16384u

/* PLAY's package check and process start, on a worker so the launcher keeps
 * drawing (#1298). Checking a retail package hashes every artifact it lists,
 * several hundred MB, and the launch used to do that up to three times on the
 * UI thread: the window stopped responding for about 20 s, Windows replaced it
 * with a ghost, and the runtime's foreground request was refused. The app is
 * touched only by player_app_launch_begin and _finish, on this thread. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    /* The launcher music is still fading out (#2207): the worker, which starts the
       game's process, waits until the launcher holds no audio stream. */
    bool awaiting_audio;
    PlayerUiTestLaunch test;
    /* The shared stick's first move (#2744), written by the worker between groups and read
       by the event loop for the start card; cancel goes the other way. */
    SDL_AtomicInt move_active;
    SDL_AtomicInt move_done;
    SDL_AtomicInt move_total;
    SDL_AtomicInt move_cancel;
    PlayerLaunchWork work;
} PlayerLaunchJob;

static int player_launch_job_count(size_t value) {
    return value > (size_t)INT_MAX ? INT_MAX : (int)value;
}

/* On the worker, between two groups of the first move: publish how far it is and whether the
   start card shows it, and stop when the user asked to. */
static bool player_launch_job_move_step(void *context, size_t groups_done, size_t groups_total) {
    PlayerLaunchJob *job = (PlayerLaunchJob *)context;
    SDL_SetAtomicInt(&job->move_done, player_launch_job_count(groups_done));
    SDL_SetAtomicInt(&job->move_total, player_launch_job_count(groups_total));
    const bool cancelled = SDL_GetAtomicInt(&job->move_cancel) != 0;
    SDL_SetAtomicInt(&job->move_active,
                     player_launch_move_shown(groups_done, groups_total, cancelled) ? 1 : 0);
    return !cancelled;
}

static void player_launch_job_run(PlayerLaunchJob *job) {
    player_ui_test_slow_start(&job->test);
    player_launch_work_run(&job->work);
    SDL_SetAtomicInt(&job->done, 1);
}

static int SDLCALL player_launch_thread_main(void *data) {
    player_launch_job_run((PlayerLaunchJob *)data);
    return 0;
}

/* Starts the launch worker, or runs the launch here when no thread can start. */
static void player_launch_job_spawn(PlayerLaunchJob *job, bool launcher_audio_closed) {
    job->awaiting_audio = false;
    player_ui_test_report_launch_worker(launcher_audio_closed);
    job->thread = SDL_CreateThread(player_launch_thread_main, "nakagawa-launch", job);
    if (!job->thread) {
        /* No worker: run the launch here, as the launcher always did. */
        fprintf(stderr, "[PLAYER] Launch worker could not start (%s); launching inline.\n",
                SDL_GetError());
        player_launch_job_run(job);
    }
}

/* `launcher_audio_closed`: the launcher holds no audio stream (music or UI sounds).
   Otherwise the job waits, launch_pending, while the music fades out and the sounds
   close, and player_launch_job_poll starts the worker once both have let go of the
   device. */
static PlayerLaunchJob *player_launch_job_start(PlayerApp *app, int game_index,
                                                bool launcher_audio_closed, PlayerRun *run) {
    PlayerLaunchJob *job = (PlayerLaunchJob *)calloc(1, sizeof(*job));
    if (!job) {
        (void)player_app_launch_game(app, game_index);
        return NULL;
    }
    if (!player_app_launch_begin(app, game_index, &job->work)) {
        free(job);
        return NULL;
    }
    player_ui_test_report_launch_work(&job->work);
    job->work.stick_move_step = player_launch_job_move_step;
    job->work.stick_move_context = job;
    job->work.older_save.stop = player_closing;
    app->stick_move_active = false;
    app->stick_move_cancel_requested = false;
    player_achievements_prepare_launch(run, &job->work);
    {
        const char *slow = player_ui_test_slow_start_text();
        uint32_t slow_ms = 0u;
        if (slow && player_parse_positive_u32(slow, 60000u, &slow_ms)) {
            job->test.slow_start_ms = slow_ms;
        }
    }
    app->launch_pending = true;
    snprintf(app->launch_pending_disc_id, sizeof(app->launch_pending_disc_id), "%s",
             job->work.game.disc_id);
    snprintf(app->launch_pending_iso_path, sizeof(app->launch_pending_iso_path), "%s",
             job->work.game.iso_path);
    if (launcher_audio_closed) {
        player_launch_job_spawn(job, true);
    } else {
        job->awaiting_audio = true;
    }
    return job;
}

/* Hands a finished launch to the app. Returns the job while it still runs and
 * NULL once it is handed back; `wait` blocks until then (shutdown only). A job
 * waiting for the launcher music starts its worker once `launcher_audio_closed`;
 * at shutdown it is dropped, since no game's process has started for it. */
static PlayerLaunchJob *player_launch_job_poll(PlayerApp *app, PlayerLaunchJob *job,
                                               bool wait, bool launcher_audio_closed,
                                               PlayerRun *run) {
    if (!job) return NULL;
    if (job->awaiting_audio) {
        if (wait) {
            fprintf(stderr, "[PLAYER] Launch of %s dropped: the player closed before the "
                            "game started.\n", job->work.game.disc_id);
            app->launch_pending = false;
            app->launch_pending_disc_id[0] = '\0';
            app->launch_pending_iso_path[0] = '\0';
            player_achievements_stop_channel(run);
            player_launch_work_release(&job->work);
            free(job);
            return NULL;
        }
        if (!launcher_audio_closed) return job;
        player_launch_job_spawn(job, true);
    }
    /* The start card follows the first move while it runs, and Cancel reaches the worker. */
    if (app->stick_move_cancel_requested) SDL_SetAtomicInt(&job->move_cancel, 1);
    app->stick_move_active = SDL_GetAtomicInt(&job->move_active) != 0;
    app->stick_move_done = (size_t)SDL_GetAtomicInt(&job->move_done);
    app->stick_move_total = (size_t)SDL_GetAtomicInt(&job->move_total);
    if (wait) SDL_SetAtomicInt(&job->move_cancel, 1);
    /* A failed launch needs its own card. A started child already needs a reader. */
    if (!wait && (!SDL_GetAtomicInt(&job->done) ||
                  !player_app_can_finish_launch(app, &job->work))) return job;
    if (job->thread) SDL_WaitThread(job->thread, NULL);
    app->launch_pending = false;
    app->launch_pending_disc_id[0] = '\0';
    app->launch_pending_iso_path[0] = '\0';
    bool started = player_app_launch_finish(app, &job->work);
    if (!started) player_achievements_stop_channel(run);
    free(job);
    return NULL;
}

static void player_report_acceptance_runtime_unavailable(const PlayerApp *app) {
    if (app->headless_accept_presented_frames > 0u) {
        fprintf(stderr,
                "[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=runtime_unavailable\n");
    }
}

/* A command-line run whose child ended on its own keeps its output as
 * logs/game-<disc>-last.txt, as the launcher's stop paths do (#1303, #4201).
 * Called once, after the wait has reaped the child; a stopped child goes through
 * player_app_stop_game, which keeps it there. The cache file goes only once the
 * log is kept: when it cannot be, it stays as the run's only output. Returns
 * false when the log was not kept; a run with no output file to keep is true. */
static bool player_keep_command_line_run_log(PlayerApp *app) {
    if (!app->boot_event_file_path[0]) return true;
    char kept_log[NK_MAX_PATH];
    if (nk_launch_keep_run_log(app->boot_event_file_path, app->launch_session.disc_id,
                               kept_log, sizeof(kept_log))) {
        printf("[PLAYER] Game output kept in %s\n", kept_log);
        (void)nk_remove_utf8(app->boot_event_file_path);
        return true;
    }
    if (nk_platform_file_exists(app->boot_event_file_path)) {
        fprintf(stderr, "[PLAYER] Game output could not be kept in the logs folder; "
                        "it stays in %s\n", app->boot_event_file_path);
    } else {
        fprintf(stderr, "[PLAYER] Game output could not be kept: the run left no output file.\n");
    }
    return false;
}

/* Stop owns the one rotation. Cache cleanup is best-effort and cannot tell
 * the caller whether keeping the log succeeded. */
static void player_stop_command_line_game(PlayerApp *app) {
    char kept_log[NK_MAX_PATH];
    player_app_stop_game_with_log(app, kept_log, sizeof(kept_log));
    if (player_app_game_stopping(app)) {
        /* It may still be writing: the stick's lock stays with it, and its output stays. The
           launcher ends now, so it stops reading that output, without a wait. The file holds
           what arrived until then: of a long run, its first and latest parts (#3750). */
        nk_launch_output_finish(&app->launch_session, NULL, NULL, 0u, NULL);
        fprintf(stderr, "[PLAYER] The game has not ended yet; its output stays in %s\n",
                app->boot_event_file_path);
    } else if (kept_log[0]) {
        printf("[PLAYER] Game output kept in %s\n", kept_log);
    } else if (app->boot_event_file_path[0] && nk_platform_file_exists(app->boot_event_file_path)) {
        fprintf(stderr, "[PLAYER] Game output could not be kept in the logs folder; "
                        "it stays in %s\n", app->boot_event_file_path);
    } else {
        fprintf(stderr, "[PLAYER] No output file was found for the stopped game.\n");
    }
}

/* PLAY for one library entry from the command line, shared by --launch-index
 * and `--launch-now --headless-launch`: the launcher's own player_app_launch_game,
 * then a wait for the child. A headless run is bounded by the timeout above.
 * *log_not_kept reports a windowed run whose output stayed out of the logs folder. */
static int player_run_command_line_launch(PlayerApp *app, int game_index,
                                          const char *route, bool *started,
                                          bool *log_not_kept) {
    if (started) *started = false;
    if (log_not_kept) *log_not_kept = false;
    if (!player_app_launch_game(app, game_index)) {
        const char *reason = app->launch_session.last_error[0]
            ? app->launch_session.last_error
            : app->last_error.boundary_text[0] ? app->last_error.boundary_text
                                               : app->last_error.message;
        fprintf(stderr, "[PLAYER] %s failed: %s\n", route, reason);
        if (strcmp(app->last_error.error_code, "RUNTIME_PACKAGE_NOT_READY") == 0) {
            player_report_acceptance_runtime_unavailable(app);
        }
        return 4;
    }
    printf("[PLAYER] Launch argv contains --gui: %s\n",
           app->launch_session.argv_has_gui ? "yes" : "no");
    if (!app->launch_session.argv_has_gui && !app->launch_headless) {
        /* A windowed launch that lost its --gui request is a failure. */
        player_app_stop_game(app);
        return 5;
    }
    if (started) *started = true;
    /* Only the launcher's own loop signs in and serves the game's frames (#5660). */
    if (app->settings.achievements_enabled && player_app_achievements_need_play(app, game_index)) {
        fprintf(stderr, "[PLAYER] RetroAchievements is off for this game: a game started from Steam "
                        "or the command line has no achievements yet. To earn them, start it with "
                        "Play in Nakagawa.\n");
    }
    if (app->headless_accept_presented_frames > 0u) {
        uint32_t timeout_ms = app->headless_launch_timeout_ms > 0u
            ? app->headless_launch_timeout_ms : NK_HEADLESS_ACCEPTANCE_TIMEOUT_MS;
        /* A timeout is told apart from the exit code: a child that crashed
           (a signal on POSIX, a negative NTSTATUS exit code on Windows) also
           reads negative, and is a failed checkpoint, not a hang. */
        bool child_timed_out = false;
        int child_code = nk_launch_wait_status(&app->launch_session, (int)timeout_ms,
                                               &child_timed_out);
        if (child_timed_out) {
            /* The timed-out child is still running. player_app_stop_game ends it
               only while the game still counts as running, so the flag stays set
               until it has. */
            fprintf(stderr,
                    "[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=timeout timeout_ms=%u\n",
                    timeout_ms);
            player_stop_command_line_game(app);
            return 7;
        }
        player_app_finish_game_output(app);
        app->is_game_running = false;
        player_keep_command_line_run_log(app);
        if (child_code == NK_LAUNCH_EXIT_ACCEPTANCE_REACHED) {
            printf("[PLAYER] HEADLESS_ACCEPTANCE status=PASS presented_frames=%u child_exit=%d\n",
                   app->headless_accept_presented_frames, child_code);
            return 0;
        }
        if (child_code == NK_LAUNCH_EXIT_ACCEPTANCE_PRESENTER_UNAVAILABLE) {
            fprintf(stderr,
                    "[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=presenter_unavailable child_exit=%d\n",
                    child_code);
            return 8;
        }
        fprintf(stderr,
                "[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=checkpoint_not_reached child_exit=%d requested_presented_frames=%u\n",
                child_code, app->headless_accept_presented_frames);
        return 8;
    }
    if (!app->launch_session.argv_has_gui) {
        /* Headless launch: the same player-owned session, spawned without a
           window so a host with no display can still run it. The bound is
           the whole check -- a run that has not ended inside it is reported
           as a timeout with a distinct status, never as a launch. */
        bool headless_timed_out = false;
        int headless_code = nk_launch_wait_status(&app->launch_session,
                                                  NK_HEADLESS_LAUNCH_TIMEOUT_MS,
                                                  &headless_timed_out);
        if (headless_timed_out) {
            fprintf(stderr,
                    "[PLAYER] Headless launch did not finish within %d ms; stopping the child.\n",
                    NK_HEADLESS_LAUNCH_TIMEOUT_MS);
            player_stop_command_line_game(app);
            return 7;
        }
        player_app_finish_game_output(app);
        app->is_game_running = false;
        player_keep_command_line_run_log(app);
        printf("[PLAYER] Headless launch child exited with code %d.\n", headless_code);
        return headless_code;
    }
    int child_code = nk_launch_wait(&app->launch_session, -1);
    player_app_finish_game_output(app);
    app->is_game_running = false;
    const char *sdl_failure = player_app_sdl_start_failure(app, child_code);
    bool kept = player_keep_command_line_run_log(app);
    if (log_not_kept) *log_not_kept = !kept;
    printf("[PLAYER] %s child exited with code %d.\n", route, child_code);
    if (sdl_failure) {
        /* Windows refused the game's SDL file before the game ran (#6168). There is no launcher
           window for the error card here, so it is reported as a game that did not start. */
        snprintf(app->launch_session.last_error, sizeof(app->launch_session.last_error),
                 "%s" NK_SDL_REPAIR_GAME, sdl_failure);
        fprintf(stderr, "[PLAYER] %s failed: %s\n", route, app->launch_session.last_error);
        if (started) *started = false;
    }
    return child_code < 0 ? 6 : child_code;
}

/* ---- The command line: one option table, one parser ----
 *
 * Every option the player takes is named once in k_player_cli_options; --help is printed from it
 * and player_cli_normalize checks the whole command line against it before anything else reads
 * it. A value option takes its value as `--name=value` or `--name value` (what a launcher
 * template such as Pegasus, ES-DE, LaunchBox or Steam ROM Manager writes). A value option with
 * no value, or a value on a switch, is refused by name and the process exits 2.
 *
 * An unknown option or a stray argument (a file dragged onto the program, "Open with", an old
 * shortcut) depends on what the command line starts. Beside an `unattended` option (one that runs
 * without the launcher window, --help and --version included) it is refused the same way, so a
 * script or launcher that passes a wrong option still fails with exit code 2. A start that opens
 * the launcher ignores it, as the player did before the parser became strict: the log names it
 * and the library shows a notice saying what was ignored (player_cli_notice). Nothing is ignored
 * in silence. The rest of startup sees only the canonical `--name=value` form. */
typedef struct {
    const char *name;   /* "--iso" */
    const char *value;  /* NULL for a switch; else the value's name in --help */
    const char *help;   /* NULL: left out of --help (harness options, legacy spellings) */
    bool empty_ok;      /* `--name=` is a real value (an empty event script) */
    bool unattended;    /* runs without the launcher window: a bad argument beside it exits 2 */
} PlayerCliOption;

static const PlayerCliOption k_player_cli_options[] = {
    {"--help", NULL, "Print this list and exit.", false, true},
    {"--version", NULL, "Print the version and build commit on one line and exit.", false, true},
    {"--user-data-root", "<folder>", "Keep the library, settings, logs and saves in <folder>.",
     false, false},
    {"--iso", "<path>",
     "Add a disc image (with --stage, --stage-only, --prepare or --launch-now).", false, false},
    {"--game", "<path>", "The same as --iso.", false, false},
    {"--stage", NULL, "Stage the --iso image into the library, then open the launcher.", false,
     false},
    {"--stage-only", NULL, "Stage the --iso image and exit.", false, true},
    {"--prepare", NULL,
     "Stage the --iso image, build it for this device without a window, print progress, then "
     "exit.",
     false, true},
    {"--expect-disc", "<disc ID>", "With --prepare: refuse any disc but this one.", false, true},
    {"--launch-now", NULL, "Start the --iso game without opening the launcher window.", false,
     true},
    {"--launch-title", "<disc ID>",
     "Start a library game by disc ID (or <disc ID>:<SHA-1>) without the launcher window.",
     false, true},
    {"--launch-index", "<N>", "Start the library game at place N (0 up).", false, true},
    {"--runtime-root", "<path>", "Use a runtime folder (a checkout or a title package).", false,
     false},
    {"--runtime-bin", "<path>", NULL, false, false}, /* the old spelling of --runtime-root */
    {"--manifest-overlay", "<file>", "Load one more title manifest.", false, false},
    {"--view", "<name>", NULL, false, false},
    {"--screenshot", "<bmp>", "Draw one page, save it as a BMP and exit.", false, true},
    {"--width", "<W>", NULL, false, false},
    {"--height", "<H>", NULL, false, false},
    {"--render-scale", "<S>", NULL, false, false},
    {"--headless-launch", NULL, "Run the launched game without a window.", false, true},
    {"--headless-accept-presented-frames", "<N>", NULL, false, true},
    {"--headless-timeout-ms", "<N>", NULL, false, true},
    {"--experimental-60hz", NULL, "Run at 60 Hz for this session only (experimental).", false,
     false},
    {"--cheats", NULL, "Turn cheats on for this session, from each game's own file.", false,
     false},
    {"--cheats-file", "<path>", "Turn cheats on for this session, from this cheat file.", false,
     false},
    {"--demo", NULL, NULL, false, false},
    {"--empty", NULL, NULL, false, false},
    {"--wizard", NULL, NULL, false, false},
    {"--ui", "<ignored>", NULL, false, false}, /* removed; old shortcuts still pass --ui=next */
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* The UI regression harness drives the launcher window, so none of these is unattended. */
    {"--ui-test-events", "<events>", NULL, true, false},
    {"--ui-test-screenshot", "<bmp>", NULL, false, false},
    {"--ui-test-error-code", "<code>", NULL, false, false},
    {"--ui-test-iso-path", "<path>", NULL, false, false},
    {"--ui-test-wait-background", NULL, NULL, false, false},
    {"--ui-test-catalog-reload-path", "<path>", NULL, false, false},
    {"--ui-test-catalog-reload-count", "<N>", NULL, false, false},
#endif
};

typedef struct {
    int argc;
    char **argv;      /* argv[0], then each option as `--name` or `--name=value`; no --help/--version */
    bool help;
    bool version;
    bool unattended;  /* an option marked unattended was given */
    size_t ignored_count;  /* unknown options and stray arguments */
    bool ignored_bare;     /* a stray argument (a file handed to the program) is among them */
    bool ignored_cut;      /* `ignored` ran out of room and ends in "..." */
    /* Each ignored argument, quoted: an unknown option by its name (no value), a stray argument
       by its file name, never its folders. For the log and the library's notice. */
    char ignored[384];
    char refusal[512];  /* the first ignored argument's refusal, for an unattended command line */
    char error[512];    /* "" when the command line is good */
} PlayerCli;

static const PlayerCliOption *player_cli_find(const char *name, size_t length) {
    for (size_t i = 0; i < sizeof(k_player_cli_options) / sizeof(k_player_cli_options[0]); i++) {
        const char *known = k_player_cli_options[i].name;
        if (strlen(known) == length && strncmp(known, name, length) == 0) {
            return &k_player_cli_options[i];
        }
    }
    return NULL;
}

/* The last part of a path, so a notice names a file handed to the program without its folders. */
static const char *player_cli_file_name(const char *arg) {
    const char *name = arg;
    for (const char *p = arg; *p != '\0'; p++) {
        if ((*p == '/' || *p == '\\') && p[1] != '\0') name = p + 1;
    }
    return name;
}

/* Notes one ignored argument (its first `length` bytes) in cli->ignored, each control or
   bidirectional character in it shown as '?' (player_visible_text, #3781). */
static void player_cli_ignore(PlayerCli *cli, const char *text, size_t length, bool bare) {
    char shown[sizeof(cli->ignored)];
    length = player_visible_text(text, length, shown, sizeof(shown));
    text = shown;
    const size_t room = sizeof(cli->ignored) - 4u; /* "..." and its NUL always fit after */
    const size_t used = strlen(cli->ignored);
    const char *gap = cli->ignored_count > 0u ? ", " : "";
    if (!cli->ignored_cut) {
        if (used + strlen(gap) + length + 2u < room) {
            snprintf(cli->ignored + used, sizeof(cli->ignored) - used, "%s'%.*s'", gap,
                     (int)length, text);
        } else {
            snprintf(cli->ignored + used, sizeof(cli->ignored) - used, "...");
            cli->ignored_cut = true;
        }
    }
    cli->ignored_count++;
    if (bare) cli->ignored_bare = true;
}

/* Checks the command line against the table and rewrites it to the canonical form. The strings it
   builds live until the process ends. False, with cli->error set, for the first bad argument; an
   unknown option or a stray argument is bad only beside an unattended option (see above). */
static bool player_cli_normalize(PlayerCli *cli, int argc, char *argv[]) {
    memset(cli, 0, sizeof(*cli));
    cli->argv = (char **)calloc((size_t)(argc > 0 ? argc : 1) + 1u, sizeof(char *));
    if (!cli->argv) {
        snprintf(cli->error, sizeof(cli->error), "Out of memory reading the command line.");
        return false;
    }
    if (argc > 0) cli->argv[cli->argc++] = argv[0];
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strncmp(arg, "--", 2) != 0 || arg[2] == '\0') {
            if (!cli->refusal[0]) {
                char shown[256]; /* the refusal's words and this always fit */
                (void)player_visible_text(arg, strlen(arg), shown, sizeof(shown));
                snprintf(cli->refusal, sizeof(cli->refusal),
                         "Unexpected argument '%s': every option starts with -- (a game is given "
                         "as --iso <path> or --launch-title <disc ID>).", shown);
            }
            const char *name = player_cli_file_name(arg);
            player_cli_ignore(cli, name, strlen(name), true);
            continue;
        }
        const char *equals = strchr(arg, '=');
        const size_t name_length = equals ? (size_t)(equals - arg) : strlen(arg);
        const PlayerCliOption *option = player_cli_find(arg, name_length);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        /* A misspelt harness option would leave a UI test testing nothing (#3781). */
        if (!option && name_length >= 10u && strncmp(arg, "--ui-test-", 10u) == 0) {
            char shown[256];
            (void)player_visible_text(arg, name_length, shown, sizeof(shown));
            snprintf(cli->error, sizeof(cli->error), "Unknown option: %s.", shown);
            return false;
        }
#endif
        if (!option) {
            if (!cli->refusal[0]) {
                char shown[256]; /* the refusal's words and this always fit */
                (void)player_visible_text(arg, name_length, shown, sizeof(shown));
                snprintf(cli->refusal, sizeof(cli->refusal), "Unknown option: %s.", shown);
            }
            player_cli_ignore(cli, arg, name_length, false);
            /* `--name value`: the next argument is its value, ignored with it, never shown. A
               value that starts with -- can't be told from an option, so it is named as one:
               hiding it would hide a mistyped option too (#3781). */
            if (!equals && i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) i++;
            continue;
        }
        if (option->unattended) cli->unattended = true;
        if (!option->value) {
            if (equals) {
                snprintf(cli->error, sizeof(cli->error), "%s takes no value (got '%s').",
                         option->name, equals + 1);
                return false;
            }
            if (strcmp(option->name, "--help") == 0) cli->help = true;
            else if (strcmp(option->name, "--version") == 0) cli->version = true;
            else cli->argv[cli->argc++] = (char *)arg;
            continue;
        }
        const char *value = NULL;
        if (equals) {
            value = equals + 1;
        } else if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) {
            value = argv[++i];
        }
        if (!value || (!value[0] && !option->empty_ok)) {
            snprintf(cli->error, sizeof(cli->error),
                     "%s needs a value: write %s=%s or %s %s.", option->name, option->name,
                     option->value, option->name, option->value);
            return false;
        }
        const size_t joined_size = strlen(option->name) + 1u + strlen(value) + 1u;
        char *joined = (char *)malloc(joined_size);
        if (!joined) {
            snprintf(cli->error, sizeof(cli->error), "Out of memory reading the command line.");
            return false;
        }
        snprintf(joined, joined_size, "%s=%s", option->name, value);
        cli->argv[cli->argc++] = joined;
    }
    if (cli->ignored_count > 0u && cli->unattended) {
        memcpy(cli->error, cli->refusal, sizeof(cli->error));
        return false;
    }
    return true;
}

/* The library's notice for what a start that opens the launcher ignored, or "" (ACCESSIBILITY.md:
   plain words that say what happened and what to do, shown as text, not by colour alone). */
static void player_cli_notice(const PlayerCli *cli, char *out, size_t size) {
    if (cli->ignored_count == 0u) {
        out[0] = '\0';
        return;
    }
    snprintf(out, size, "Nakagawa did not use what it was started with: %s. %s", cli->ignored,
             cli->ignored_bare
                 ? "To add a game, press O or drag its disc image onto this window."
                 : "Check the shortcut that starts it (nakagawa_player --help lists the options).");
}

/* ---- Exit codes: the one table --help and docs/SETUP.md both come from ----
 * test_player_ui.py checks the three agree. A code is reachable from several routes, so each row
 * names every cause. */
typedef struct {
    int code;
    const char *meaning;
} PlayerExitCode;

static const PlayerExitCode k_player_exit_codes[] = {
    {0, "Done. A game that was started returns its own exit code instead, whatever it is."},
    {1, "The launcher window could not be created, a UI test failed, a --screenshot could not be saved, the manifest overlay could not be loaded, or a --stage-only, --prepare or --headless-launch run could not read, convert or inspect the disc image."},
    {2, "The command line, the data folder, the --launch-title name or the library entry was refused, staging needs a supported --iso, or the --prepare disc is not the one --expect-disc names."},
    {3, "The game has no runtime prepared for this device (build it in Nakagawa Recomp), or staging (--stage-only, --prepare, or --launch-now with --headless-launch) cannot set it up (not in the catalog, no profile, out of memory), or --prepare has no build tools it may use without asking."},
    {4, "The game or the launcher could not start, an experimental profile could not be made, staging (--stage-only, --prepare, or --launch-now with --headless-launch) failed, or a --prepare build failed."},
    {5, "The game's window request was lost."},
    {6, "The game ended abnormally (a crash), or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game's folder path is too long for the library record."},
    {7, "A headless run timed out, or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game could not be saved to the library."},
    {8, "A headless acceptance checkpoint was not reached, or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game's data folder could not be checked."},
    {9, "In staging (--stage-only, --prepare, or --launch-now with --headless-launch), another run holds the game's staging, or a file takes the game's folder name."},
    {10, "Windows couldn't load SDL3.dll."},
    {11, "Windows couldn't load SDL3_ttf.dll."},
};

static void player_cli_print_usage(void) {
    printf("Usage: nakagawa_player [options]\n\n"
           "A value is written --name=value or --name value; quote a path with spaces.\n\n");
    for (size_t i = 0; i < sizeof(k_player_cli_options) / sizeof(k_player_cli_options[0]); i++) {
        const PlayerCliOption *option = &k_player_cli_options[i];
        if (!option->help) continue;
        char left[64];
        snprintf(left, sizeof(left), "%s%s%s", option->name, option->value ? " " : "",
                 option->value ? option->value : "");
        printf("  %-30s %s\n", left, option->help);
    }
    printf("\nExit codes (a start from the command line; --stage-only and --headless-launch runs use them too):\n");
    for (size_t i = 0; i < sizeof(k_player_exit_codes) / sizeof(k_player_exit_codes[0]); i++) {
        printf("  %d  %s\n", k_player_exit_codes[i].code, k_player_exit_codes[i].meaning);
    }
    printf("\nA missing value, or a value given to a switch, is refused with exit code 2. So is an\n"
           "unknown option or a stray argument beside one of:");
    for (size_t i = 0; i < sizeof(k_player_cli_options) / sizeof(k_player_cli_options[0]); i++) {
        if (k_player_cli_options[i].unattended && k_player_cli_options[i].help) {
            printf(" %s", k_player_cli_options[i].name);
        }
    }
    printf(".\nA start that opens the launcher ignores one and names it there and in the log.\n");
}

/* --user-data-root=<folder> makes this process keep its library, title
 * manifests, packages and staged games in <folder>, the same meaning as
 * nk_cli's --user-data-root, and its settings, cache, logs and saves in the
 * folder's config, cache, logs and saves folders (nk_platform_set_app_data_dir_
 * override). It must apply before anything resolves a per-user folder, so before the output
 * streams exist: a refused folder's reason goes into `refusal`, for
 * player_start_refused to report once they do. */
static bool player_apply_user_data_root(int argc, char *argv[], char *refusal,
                                        size_t refusal_size) {
    static const char prefix[] = "--user-data-root=";
    bool explicit_root = false;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], prefix, sizeof(prefix) - 1u) == 0) explicit_root = true;
    }
    /* Portable mode (#1850): a portable.txt beside the executable moves the root to
       <executable folder>/data. An explicit --user-data-root is the more specific
       request and wins; a marker whose folder cannot be written is refused, never
       answered with the default root. */
    if (!explicit_root) {
        NkPortableResolution portable;
        if (nk_portable_apply(&portable) == NK_PORTABLE_REFUSED) {
            fprintf(stderr, "[PLAYER] %s\n", portable.message);
            /* A double-clicked player has no console to print to. */
            player_host_show_simple_message_box(SDL_MESSAGEBOX_ERROR,
                                                "Nakagawa Recomp can't start in portable mode",
                                                portable.message, NULL);
            return false;
        }
    }
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], prefix, sizeof(prefix) - 1u) != 0) continue;
        const char *requested = argv[i] + sizeof(prefix) - 1u;
        char absolute[NK_MAX_PATH];
        if (!requested[0] ||
            !nk_platform_mkdir_p_private(requested) ||
            !nk_platform_absolute_path(requested, absolute, sizeof(absolute)) ||
            strlen(absolute) + 64u >= NK_MAX_PATH ||
            !nk_platform_set_app_data_dir_override(absolute)) {
            char shown[NK_MAX_PATH];
            (void)player_visible_text(requested, strlen(requested), shown, sizeof(shown));
            snprintf(refusal, refusal_size,
                     "The data folder given with --user-data-root could not be used: '%s'. "
                     "Choose a short folder path you can write to and try again.", shown);
            return false;
        }
    }
    return true;
}

/* A shortcut has no console to read. A windowless run only logs the reason so no script
   waits for a click. */
static void player_start_refused(const PlayerCli *cli, const char *message) {
    static const char *const windowless[] = {
        "--stage-only", "--prepare", "--screenshot=", "--headless-launch",
    };
    fprintf(stderr, "[PLAYER] %s\n", message);
    if (cli->help || cli->version) return;
    for (int i = 1; i < cli->argc; i++) {
        for (size_t k = 0; k < sizeof(windowless) / sizeof(windowless[0]); k++) {
            if (strncmp(cli->argv[i], windowless[k], strlen(windowless[k])) == 0) return;
        }
    }
    player_host_show_simple_message_box(SDL_MESSAGEBOX_ERROR, "Nakagawa Recomp can't start",
                                        message, NULL);
}

static bool player_prerequisite_data_root(const PlayerApp *app,
                                          char *out, size_t out_size) {
    if (!app || !out || out_size == 0) return false;
    if (app->runtime_root[0]) {
        int n = snprintf(out, out_size, "%s", app->runtime_root);
        return n > 0 && (size_t)n < out_size;
    }
    return nk_platform_get_app_data_dir(out, out_size);
}

/* Only Windows builds had an older profile location; the POSIX backend reports
   none (nk_platform_get_legacy_app_data_dir), so this says nothing there. */
static void player_report_legacy_data_root(void) {
    static bool reported = false;
    if (reported) return;
    reported = true;

    char data_root[32768] = "";
    char legacy_root[32768];
    bool has_data_root = nk_platform_resolve_app_data_dir(data_root, sizeof(data_root));
    if (!nk_platform_get_legacy_app_data_dir(legacy_root, sizeof(legacy_root)) ||
        !nk_platform_dir_exists(legacy_root) ||
        (has_data_root && nk_platform_dir_exists(data_root))) {
        return;
    }
    fprintf(stderr,
        "LEGACY_DATA_DIR_FOUND: old_path=\"%s\" new_path=\"%s\". "
        "Move the old data manually; the player will not move or delete it.\n",
        legacy_root,
        has_data_root ? data_root : "unavailable; set LOCALAPPDATA or APPDATA");
}

/* ---- The packed tools of the Windows ZIP (#4266) --------------------------------------
   package_builder_unpack_tools on a worker, while the launcher stays usable. */

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt done_kib;
    SDL_AtomicInt total_kib;
    char install_root[NK_MAX_PATH];
    char data_root[NK_MAX_PATH];
    PackageUnpackResult result;
    char code[48];
    char message[512];
} PlayerUnpackJob;

static PlayerUnpackJob *s_unpack_job;

static bool player_unpack_progress(void *context, uint64_t done, uint64_t total) {
    PlayerUnpackJob *job = (PlayerUnpackJob *)context;
    SDL_SetAtomicInt(&job->total_kib, (int)(total / 1024u));
    SDL_SetAtomicInt(&job->done_kib, (int)(done / 1024u));
    return SDL_GetAtomicInt(&job->cancel) == 0;
}

static int SDLCALL player_unpack_thread_main(void *userdata) {
    PlayerUnpackJob *job = (PlayerUnpackJob *)userdata;
    job->result = package_builder_unpack_tools(job->install_root, job->data_root,
                                               player_unpack_progress, job, job->code,
                                               sizeof(job->code), job->message, sizeof(job->message));
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

static void player_unpack_poll(PlayerApp *app) {
    PlayerUnpackJob *job = s_unpack_job;
    if (!job) {
        if (app->prerequisites.phase != PLAYER_PREREQ_UNPACK) return;
        job = (PlayerUnpackJob *)calloc(1, sizeof(*job));
        if (job && player_prerequisite_data_root(app, job->data_root, sizeof(job->data_root))) {
            snprintf(job->install_root, sizeof(job->install_root), "%s", app->install_root);
            job->thread = SDL_CreateThread(player_unpack_thread_main, "nakagawa-unpack", job);
        }
        if (!job || !job->thread) {
            free(job);
            player_app_unpack_finished(app, PACKAGE_UNPACK_FAILED, "PREREQUISITE_INSTALL_FAILED",
                                       "The build tools could not be installed. Check the details, "
                                       "then try again.");
            return;
        }
        s_unpack_job = job;
        player_dev_log_add(app, "build", "unpacking the build tools");
    }
    if (app->prerequisites.cancel_requested) SDL_SetAtomicInt(&job->cancel, 1);
    /* Read first: the last bytes are set before it. */
    const bool done = SDL_GetAtomicInt(&job->done) != 0;
    player_app_prereq_update_progress(app, "", 0, 0,
                                      (uint64_t)SDL_GetAtomicInt(&job->done_kib) * 1024u,
                                      (uint64_t)SDL_GetAtomicInt(&job->total_kib) * 1024u);
    if (!done) return;
    SDL_WaitThread(job->thread, NULL);
    s_unpack_job = NULL;
    player_dev_log_add(app, "build", "unpacking the build tools ended (%d) %s %s", (int)job->result,
                       job->code, job->message);
    player_app_unpack_finished(app, job->result, job->code, job->message);
    free(job);
    /* Not asked again whether the tools are there: when another program took one, the page says
       that Python is missing, and the unpacking doesn't start over and over. */
    if (player_app_unpack_take_report(app)) player_report_show(app);
}

/* Closing: the worker stops between two files and removes what it wrote. */
static void player_unpack_shutdown(void) {
    if (!s_unpack_job) return;
    SDL_SetAtomicInt(&s_unpack_job->cancel, 1);
    SDL_WaitThread(s_unpack_job->thread, NULL);
    free(s_unpack_job);
    s_unpack_job = NULL;
}

static const char *player_prerequisite_display_name(const PlayerApp *app,
                                                     const char *item_id) {
    if (!app || !item_id) return item_id ? item_id : "";
    for (size_t i = 0; i < app->prerequisites.items.count; i++) {
        const PackagePrerequisite *item = &app->prerequisites.items.items[i];
        if (strcmp(item->id, item_id) == 0) return item->name;
    }
    return item_id;
}

static void player_start_prerequisite_operation(PlayerApp *app) {
    if (!app || app->prerequisite_job_started || app->prerequisite_fetcher_started) return;
    if (app->prerequisites.phase != PLAYER_PREREQ_BOOTSTRAP &&
        app->prerequisites.phase != PLAYER_PREREQ_DOWNLOAD) return;

    char data_root[NK_MAX_PATH];
    if (!player_prerequisite_data_root(app, data_root, sizeof(data_root))) {
        char unavailable[256];
        snprintf(unavailable, sizeof(unavailable), "%s and retry.",
                 player_data_dir_unavailable_text(nk_platform_host_kind()));
        player_app_prereq_fail(app, "DATA_DIR_UNAVAILABLE", unavailable);
        return;
    }

    if (app->prerequisites.phase == PLAYER_PREREQ_BOOTSTRAP) {
        const PackagePrerequisite *python_item = NULL;
        for (size_t i = 0; i < app->prerequisites.items.count; i++) {
            if (strcmp(app->prerequisites.items.items[i].id, "cpython-embed-amd64") == 0) {
                python_item = &app->prerequisites.items.items[i];
                break;
            }
        }
        if (!python_item || !package_builder_bootstrap_python_start(
                &app->bootstrap_session, python_item, data_root)) {
            player_app_prereq_fail(app, "PYTHON_BOOTSTRAP_START_FAILED",
                "Nakagawa couldn't start installing Python. Check that it can write to its data folder, then try again.");
            return;
        }
        app->prerequisite_job_started = true;
        app->prerequisites.current_item[0] = '\0';
        app->prerequisites.item_received_bytes = 0;
        app->prerequisites.item_total_bytes = python_item->size_bytes;
        app->prerequisites.total_received_bytes = 0;
        return;
    }

    char python_path[NK_MAX_PATH];
    char cli_path[NK_MAX_PATH];
    PackagePythonCheck python_check;
    if (package_builder_check_python_in_root(app->install_root, data_root, python_path,
                                             sizeof(python_path),
                                             &python_check) != PACKAGE_PYTHON_OK) {
        player_app_prereq_no_python(app, &python_check);
        return;
    }
    if (!package_builder_find_cli(app->install_root, cli_path, sizeof(cli_path))) {
        player_app_prereq_fail(app, "CLI_NOT_FOUND", NULL); /* its card has its own sentence */
        return;
    }
    /* The build tools' log goes to the one logs folder (#2003). */
    char log_dir[NK_MAX_PATH];
    if (!player_app_logs_dir(log_dir, sizeof(log_dir))) {
        player_app_prereq_fail(app, "DATA_DIR_UNAVAILABLE",
            "The app-data log folder could not be created. Free disk space or check permissions, then retry.");
        return;
    }
    (void)player_app_prereq_start_fetch(app, python_path, cli_path, data_root, log_dir);
}

static void player_update_prerequisite_operation(PlayerApp *app) {
    if (!app) return;
    if (app->prerequisites.phase == PLAYER_PREREQ_BOOTSTRAP &&
        !app->prerequisite_job_started) {
        if (app->prerequisites.cancel_requested) {
            player_app_prereq_finish_cancel(app);
        } else {
            player_start_prerequisite_operation(app);
        }
    }
    if (app->prerequisites.phase == PLAYER_PREREQ_BOOTSTRAP &&
        app->prerequisite_job_started) {
        if (app->prerequisites.cancel_requested) {
            package_builder_bootstrap_python_cancel(&app->bootstrap_session);
        }
        uint64_t received = 0;
        bool finished = false;
        bool succeeded = false;
        char code[48] = "";
        char message[512] = "";
        package_builder_bootstrap_python_poll(&app->bootstrap_session, &received,
            &finished, &succeeded, code, sizeof(code), message, sizeof(message));
        player_app_prereq_update_progress(app,
            player_prerequisite_display_name(app, "cpython-embed-amd64"), received,
            app->prerequisites.item_total_bytes, received,
            app->prerequisites.total_bytes);
        if (finished && app->prerequisite_job_started) {
            package_builder_bootstrap_python_close(&app->bootstrap_session);
            app->prerequisite_job_started = false;
            if (succeeded) {
                app->prerequisite_bootstrap_ready = true;
                app->prerequisites.bootstrap_python = false;
                app->prerequisites.phase = PLAYER_PREREQ_DOWNLOAD;
                app->prerequisites.item_received_bytes = app->prerequisites.item_total_bytes;
                app->prerequisites.total_received_bytes = app->prerequisites.item_total_bytes;
            } else if (app->prerequisites.cancel_requested) {
                player_app_prereq_finish_cancel(app);
            } else {
                player_app_prereq_fail(app, code[0] ? code : "PYTHON_BOOTSTRAP_FAILED",
                    message[0] ? message : "The verified CPython runtime could not be installed. Check the connection and app-data space, then retry.");
            }
        }
    }

    if (app->prerequisites.phase == PLAYER_PREREQ_DOWNLOAD &&
        !app->prerequisite_fetcher_started) {
        if (app->prerequisites.cancel_requested) {
            player_app_prereq_finish_cancel(app);
        } else {
            player_start_prerequisite_operation(app);
        }
    }
    if (app->prerequisites.phase == PLAYER_PREREQ_DOWNLOAD &&
        app->prerequisite_fetcher_started) {
        if (app->prerequisites.cancel_requested && !app->prerequisite_cancel_sent) {
            package_builder_request_prerequisite_cancel(&app->build_session,
                app->build_session.cancel_file_path);
            app->prerequisite_cancel_sent = true;
        }
        player_app_poll_package_build(app, SDL_GetTicks());
        player_app_prereq_update_progress(app,
            player_prerequisite_display_name(app, app->build_session.current_item_id),
            app->build_session.item_received_bytes, app->build_session.item_total_bytes,
            app->build_session.total_received_bytes, app->build_session.total_bytes);
        if (!app->build_session.is_building) {
            app->prerequisite_fetcher_started = false;
            if (app->prerequisites.cancel_requested || app->build_session.is_cancelled ||
                strcmp(app->build_session.failure_code, "INSTALL_CANCELLED") == 0) {
                player_app_prereq_finish_cancel(app);
            } else if (app->build_session.is_failed) {
                player_app_prereq_fail(app,
                    app->build_session.failure_code[0] ? app->build_session.failure_code : "PREREQUISITE_INSTALL_FAILED",
                    app->build_session.failure_boundary[0] ? app->build_session.failure_boundary :
                        "The build tools could not be installed. Check the details, then try again.");
            } else if (app->build_session.prerequisite_install_complete) {
                player_app_prereq_complete(app);
            } else {
                player_app_prereq_fail(app, "PREREQUISITE_INSTALL_FAILED",
                    "The build tool download ended before the install was complete. Try the download "
                    "again.");
            }
        }
    }
}

/* After a factory reset: a fresh copy of this player, started on its own so
 * that it outlives this process (nk_platform_spawn_process ties a child to
 * its parent's job). It finds no user data and opens on a first run. False
 * where this program's own path is unknown, or the start failed. */
static bool player_start_fresh_copy(void) {
    char exe[NK_MAX_PATH];
    if (!nk_platform_get_executable_path(exe, sizeof(exe))) return false;
    const char *args[] = { exe, NULL };
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return false;
    (void)SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)args);
    (void)SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    /* A launcher started from a terminal keeps writing there, and one started
       from the desktop finds no streams and opens player-output.txt itself. */
    (void)SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER,
                                SDL_PROCESS_STDIO_INHERITED);
    (void)SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER,
                                SDL_PROCESS_STDIO_INHERITED);
    SDL_Process *process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!process) return false;
    SDL_DestroyProcess(process);
    return true;
}

/* The game-found test views' checks: the real preflight for a disc with a
   readable PARAM.SFO and a plain or an encrypted EBOOT.BIN. */
static void player_test_view_preflight(PlayerApp *app, bool encrypted) {
    NkIsoExecutableReport executables;
    memset(&executables, 0, sizeof(executables));
    executables.eboot.present = true;
    executables.eboot.size_bytes = 4096u;
    executables.eboot.kind = encrypted ? NK_ISO_EXEC_PSP_ENCRYPTED : NK_ISO_EXEC_MIPS_ELF32;
    if (!encrypted) {
        executables.selected = NK_ISO_EXEC_SELECTION_EBOOT;
        snprintf(executables.selected_path, sizeof(executables.selected_path), "EBOOT.BIN");
    }
    player_app_build_compatibility_preflight(app, true, true, &executables);
}

/* One run of the player: what main() used to keep in locals, now shared by the
   startup, window, frame and shutdown functions below. It is static because the
   app state alone is tens of megabytes (a full library of NK_MAX_GAMES titles),
   far more than a thread's stack. */
struct PlayerRun {
    PlayerApp app;
    PlayerUiTest ui_test;
    /* The command line. */
    const char *screenshot_path;
    const char *test_view;
    const char *manifest_overlay_path;
    const char *initial_iso_path;
    const char *runtime_root_path;
    bool launch_now;
    bool stage_initial_iso;
    bool stage_only;
    /* --prepare: --stage-only, then the package build, headless (a launcher's setup step). */
    bool prepare;
    /* --expect-disc=<disc ID>: the only disc --prepare takes. */
    const char *expect_disc;
    bool launch_index_requested;
    int launch_index;
    /* --launch-title=<value>: one library game, named by its disc ID (#2152). */
    const char *launch_title;
    int override_w;
    int override_h;
    float capture_render_scale;
    /* Demo fixtures are opt-in. Defaulting them on meant a normal first
       launch with an empty library populated TEST00005 and, through
       player_app_add_game, PERSISTED it: a new user's first sight of the
       program was a game they do not have, written into their real library
       file, instead of the documented empty-library prompt. */
    bool populate_sample;
    bool force_empty;
    /* The initial disc image: a converted PSN package or an expanded compressed image. */
    char converted_iso_path[NK_MAX_PATH];
    char expanded_iso_path[NK_MAX_PATH];
    const char *initial_source_image;
    /* A compressed disc image or a PSN package given as --iso in an interactive run: taken
       once the window is open, as a picked file, so it is read and converted on the worker. */
    char deferred_pick_path[NK_MAX_PATH];
    /* A UI action a redraw from the expose watch produced (#4308); the frame loop applies it,
       since the watch runs inside SDL's event dispatch. */
    PlayerUiAction expose_action;
    unsigned expose_flow_serial;
    char expose_enhanced_disc[PLAYER_DISC_ID_KEY_LEN];
    /* The game a held action names (#4555), by disc ID and image: the list can change
       before the frame loop applies the action. Empty when the action names no game. */
    char expose_action_disc[NK_MAX_DISC_ID_LEN];
    char expose_action_image[NK_MAX_PATH];
    bool expose_action_pending;
    /* Entries at or after this index were not loaded from library.json: they are
       the bundled demo samples (or prepared showcase demos). */
    int user_library_count;
    /* The window. */
    bool interactive_window;
    bool offline_seen;   /* nk_offline() as player_follow_go_offline last saw it */
    SDL_Rect usable_bounds;
    bool have_usable_bounds;
    PlayerWindowRect requested_window;
    PlayerWindowRect startup_window;
    SDL_Window *window;
    SDL_Renderer *renderer;
    PlayerUiNk *next_ui;
    int capture_pixel_width;
    int capture_pixel_height;
    bool window_frame_measured;
    bool applied_launcher_fullscreen;
    bool launcher_handoff_attempted;
    /* The pad in use: the one pressed last, which Settings names and the prompts follow.
       Every connected controller is open and works (#4982); SDL keeps that set. */
    SDL_Gamepad *gamepad;
    SDL_JoystickID gamepad_logged;   /* the pad the log last named as in use */
    uint64_t gamepad_name_retry;
    uint64_t gamepad_name_deadline;
    bool press_drawn;   /* the last pass took no press, so that a waiting one acts first */
    /* The pad a guided calibration reads, the one in use as Calibrate was chosen (0: none).
       Another pad used meanwhile never joins its samples. */
    SDL_JoystickID calibration_pad;
    /* A controller SDL has no layout for (#2576): the one the Controls page offers to set up,
       and while it is set up, the open joystick. */
    SDL_JoystickID setup_offered;
    SDL_Joystick *setup_joystick;
    NkAch *achievements;
    /* The bridge is entered from this thread and from the guest-memory channel's frame service
       (player_ach_serve_frame); achievements_lock is the lock it was given, and it also guards
       ach_http_job. It is never held across anything that waits for the person. */
    SDL_Mutex *achievements_lock;
    SDL_AtomicInt achievements_transport_open;
    /* nk_ach_user_agent's, made once with the bridge: every request carries it. */
    char achievements_user_agent[NK_ACH_USER_AGENT_MAX];
    NkGuestMemoryChannel guest_memory_channel;
    PlayerAchHttpJob *ach_http_job;
    /* Ends the request ach_http_job's thread is making when the player closes, so shutdown
       does not wait out WinHTTP's timeouts (audit F-32444050); NULL: shutdown waits for it. */
    PackageHttpCancel *ach_http_cancel;
    char achievements_game_hash[33];
    char achievements_disc_id[MAX_DISC_ID_LEN];
    bool guest_memory_channel_active;
    /* The game's window is up and the runtime was asked whether it opened the channel. */
    bool guest_memory_channel_checked;
    bool achievements_shutting_down;
    bool achievements_login_pending;
    /* That sign-in is the form's own, not the automatic one with the stored token. */
    bool achievements_login_from_form;
    /* The sign-in form was left while this sign-in was on its way: it was ended
       (nk_ach_logout), and its answer, whatever it is, stores nothing and signs nobody in. */
    bool achievements_login_abandoned;
    bool achievements_signout_pending;
    bool achievements_queue_load_checked;
    bool achievements_queue_writable;
    /* When player_achievements_drop_unsupported looks again (SDL_GetTicks; 0: at once), and the
       disc image it hashed last, with that hash. */
    uint64_t achievements_unsupported_check_ms;
    uint32_t achievements_unsupported_wait_ms;
    char achievements_unsupported_iso[NK_MAX_PATH];
    char achievements_unsupported_hash[33];
    /* What the saved queue's load had to say, shown again once the sign-in has settled. */
    char achievements_queue_notice[160];
    /* nk_ach_events_dropped when last reported: a change is logged and shown once. */
    uint32_t achievements_events_dropped_seen;
    /* Badge pictures: one try each while a game's list uses it (ach_badges, with each slot's
       decoded picture in ach_badge_images), the first failure logged once, and a full set of
       slots logged once. The cache folder is <data>/achievements-badges (ach_badge_dir, "" when
       the data folder is unknown: nothing is cached then). ach_badge_cache_lock orders the HTTP
       thread's cache reads and writes with Sign out's delete; a write made for an older
       ach_badge_cache_epoch is not made. */
    PlayerAchBadgeSlot ach_badges[PLAYER_ACH_BADGE_SLOTS];
    NkUiImage ach_badge_images[PLAYER_ACH_BADGE_SLOTS];
    bool ach_badge_failure_logged;
    bool ach_badge_slots_full_logged;
    char ach_badge_dir[NK_MAX_PATH];
    SDL_Mutex *ach_badge_cache_lock;
    SDL_AtomicInt ach_badge_cache_epoch;
    /* The frame loop. */
    PlayerLaunchJob *launch_job;
    struct PlayerRemovalJob *removal_job;
    bool removal_result_undrawn;   /* the page after a removal has not been drawn yet */
    PlayerStagingJob *staging_job;
    PlayerPsnJob *psn_job;
    PlayerDiscCheckJob *disc_check_job;
    PlayerBuildDiscJob *build_disc_job;
    PlayerCoverArt cover_art;
    PlayerSteamArtJob *steam_art_job;
    char steam_art_key[NK_STEAM_ART_KEY_MAX + 1u];   /* the user's own; wiped at shutdown */
    PlayerStorageJob storage;
    PlayerPackageStatusJob *package_status_job;
    PlayerOutdatedScanJob *outdated_scan_job;
    PlayerDiscListJob *disc_list_job;
    bool package_status_requested[MAX_LIBRARY_GAMES];
    bool package_status_force_requested[MAX_LIBRARY_GAMES];
    uint64_t last_package_cache_generation;
    int last_package_selection;
    uint64_t last_package_scan_tick;
    uint64_t package_status_round;
    char build_check_disc_id[MAX_DISC_ID_LEN];
    uint64_t build_check_session_generation;
    uint64_t build_check_cache_generation;
    bool build_check_pending;
    /* What the host was last told about the package build, and when it was last asked
       whether Local play may reach the home network (#5103). */
    PackageBuildHostState build_host_state;
    uint64_t local_network_checked_ms;
    bool running;
    uint64_t last_tick;
    /* This frame's clock step (player_frame_begin): the one clock the Controls page's
       capture and calibration run on. */
    uint32_t frame_delta_ms;
    /* One launcher per data folder (#2006). */
    NkSingleInstance instance;
};

static void player_run_stop_older_saves(PlayerRun *run) {
    player_ui_nk_stop_older_saves(run->next_ui);
}

/* Remove from library on a worker, so the launcher keeps drawing while tens of thousands of
 * files go (#5531). The app is touched only by player_app_removal_begin and _finish, on this
 * thread; the counters below are what the card shows. */
typedef struct PlayerRemovalJob {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt stop;
    SDL_AtomicInt phase;
    SDL_AtomicInt files;
    SDL_AtomicInt percent;
    PlayerRemovalWork work;
} PlayerRemovalJob;

static bool player_removal_job_step(void *context, PlayerRemovalPhase phase, uint32_t files,
                                    int percent) {
    PlayerRemovalJob *job = (PlayerRemovalJob *)context;
    SDL_SetAtomicInt(&job->files, player_launch_job_count(files));
    SDL_SetAtomicInt(&job->percent, percent);
    SDL_SetAtomicInt(&job->phase, (int)phase);
    return SDL_GetAtomicInt(&job->stop) == 0;
}

static int SDLCALL player_removal_thread_main(void *data) {
    PlayerRemovalJob *job = (PlayerRemovalJob *)data;
    player_ui_test_hold_removal(&job->stop);
    player_removal_work_run(&job->work);
    if (player_worker_ends_alone(&job->done)) {
        free(job->work.app);   /* as player_app_removal_finish does */
        free(job);
    }
    return 0;
}

static void player_removal_failed(PlayerRun *run, const char *reason) {
    player_app_set_saves_error(&run->app, "REMOVE_FAILED", "The game was not removed", reason,
                               "Back to library", VIEW_LIBRARY);
}

static void player_removal_start(PlayerRun *run, int game_index, unsigned also) {
    PlayerApp *app = &run->app;
    char reason[sizeof(((PlayerRemovalWork *)0)->error)];
    if (run->removal_job) return;
    PlayerRemovalJob *job = (PlayerRemovalJob *)calloc(1, sizeof(*job));
    if (!job) {
        player_ui_nk_removal_ended(run->next_ui);
        player_removal_failed(run, "There was not enough memory to remove the game.");
        return;
    }
    player_run_stop_older_saves(run); /* it reads in the old folders */
    if (!player_app_removal_begin(app, game_index, also, &job->work, reason, sizeof(reason))) {
        free(job);
        player_ui_nk_removal_ended(run->next_ui);
        player_removal_failed(run, reason);
        return;
    }
    job->work.step = player_removal_job_step;
    job->work.step_context = job;
    player_ui_test_begin_removal();
    job->thread = player_ui_test_fail_remove_thread_create()
        ? NULL : SDL_CreateThread(player_removal_thread_main, "nakagawa-remove", job);
    if (!job->thread) {
        fprintf(stderr, "[PLAYER] Removal worker could not start: %s\n", SDL_GetError());
        (void)player_app_removal_finish(app, &job->work, NULL, 0);
        free(job);
        player_ui_nk_removal_ended(run->next_ui);
        player_removal_failed(run, NK_UI_STR(ADAPTER_SAVES_REOPEN_STEP_DEVICE));
        return;
    }
    run->removal_job = job;
}

/* Keeps the card's counters, and hands a finished removal to the app. */
static void player_removal_poll(PlayerRun *run) {
    PlayerRemovalJob *job = run->removal_job;
    PlayerApp *app = &run->app;
    if (!job) return;
    if (job->thread) {
        app->removal.phase = (PlayerRemovalPhase)SDL_GetAtomicInt(&job->phase);
        app->removal.files = (uint32_t)SDL_GetAtomicInt(&job->files);
        app->removal.percent = SDL_GetAtomicInt(&job->percent);
        if (!SDL_GetAtomicInt(&job->done)) return;
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
        player_ui_test_removal_ended(job->work.stopped);
        /* Release the input lock even when the failure card has to wait. */
        (void)player_app_removal_finish(app, &job->work, NULL, 0);
        run->removal_result_undrawn = true;
        player_ui_nk_removal_ended(run->next_ui);
    }
    if (!job->work.ok && app->remove_ask.why == PLAYER_NO_BACKUP_NONE) {
        if (app->active_view == VIEW_ERROR && run->running) return;
        player_removal_failed(run, job->work.error);
    }
    free(job);
    run->removal_job = NULL;
}

/* Closing stops a removal at its next file. Its game stays in the library, where the next
   Remove takes up the rest. A worker inside one long call (a backup, a slow drive) is not
   waited for beyond the bound: each deletion, backup and library write is whole by itself. */
static void player_removal_shutdown(PlayerRun *run) {
    PlayerRemovalJob *job = run->removal_job;
    if (!job) return;
    SDL_SetAtomicInt(&job->stop, 1);
    if (player_wait_done(&job->done) || !player_worker_let_go(job->thread, &job->done)) {
        player_removal_poll(run);
        return;
    }
    run->removal_job = NULL;
    fprintf(stderr, "[PLAYER] Closing without waiting for the removal. Choose Remove again to "
                    "finish it.\n");
    fflush(stderr);
}

struct PlayerAchHttpJob {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    PlayerRun *run;
    NkAchDone done_callback;
    void *done_context;
    char url[2048];
    char content_type[128];
    char user_agent[NK_ACH_USER_AGENT_MAX];
    PackageHttpCancel *cancel; /* the run's ach_http_cancel */
    char *post_data;
    size_t post_data_size;
    char *response_body;
    size_t response_body_size;
    int response_status;
    /* A badge picture's GET (nk_ach_badge_url_allowed): its host is the media host, its body is
       at most a badge's size, and it is read from and written to the cache file when it can be. */
    bool badge;
    size_t body_max;
    char cache_dir[NK_MAX_PATH];
    char cache_file[NK_ACH_BADGE_FILE_MAX]; /* nk_achievement_badge_file_name, "" for none */
    int cache_epoch;
};

/* What the startup and window steps return when the run goes on; any other value is
   the process's exit code. */
#define PLAYER_RUN_CONTINUE INT_MIN

/* The bytes of text that fit in max_bytes, for "%.*s": all of it when it fits, else cut at a
   UTF-8 character, never inside one (RetroAchievements' text is UTF-8). */
static int player_utf8_fit(const char *text, size_t max_bytes) {
    size_t length = 0u;
    if (!text) return 0;
    while (length < max_bytes && text[length]) length++;
    if (text[length])
        while (length > 0u && ((unsigned char)text[length] & 0xC0u) == 0x80u) length--;
    return length > (size_t)INT_MAX ? INT_MAX : (int)length;
}

static bool player_ach_response_append(PlayerAchHttpJob *job, const unsigned char *data,
                                       size_t size, size_t *capacity) {
    if (!job || !data || !capacity || job->response_body_size > job->body_max ||
        size > job->body_max - job->response_body_size)
        return false;
    const size_t needed = job->response_body_size + size + 1u;
    if (needed > *capacity) {
        size_t next = *capacity ? *capacity : 16384u;
        while (next < needed) {
            if (next > (job->body_max + 1u) / 2u) {
                next = job->body_max + 1u;
                break;
            }
            next *= 2u;
        }
        /* Not realloc: the old block can hold the login reply's token, so it is wiped before
           it goes back to the heap. */
        char *grown = (char *)malloc(next);
        if (!grown) return false;
        if (job->response_body) {
            memcpy(grown, job->response_body, job->response_body_size);
            nk_secure_zero(job->response_body, *capacity);
            free(job->response_body);
        }
        job->response_body = grown;
        *capacity = next;
    }
    memcpy(job->response_body + job->response_body_size, data, size);
    job->response_body_size += size;
    job->response_body[job->response_body_size] = '\0';
    return true;
}

/* Whether bytes are a badge picture the page can show: its header within a badge's limits
   (nk_ach_badge_png_ok), then the whole picture decoded within them, as the pump decodes it. */
static bool player_ach_badge_decodes(const uint8_t *bytes, size_t size, void *context) {
    (void)context;
    if (!nk_ach_badge_png_ok(bytes, size)) return false;
    const NkUiImageLimits limits = {NK_ACH_BADGE_MAX_BYTES, NK_ACH_BADGE_MAX_SIDE,
                                    NK_ACH_BADGE_MAX_SIDE};
    NkUiImage image;
    memset(&image, 0, sizeof image);
    const bool ok = nk_ui_image_decode_png(bytes, size, &limits, &image) == NK_UI_IMAGE_OK;
    nk_ui_image_free(&image);
    return ok;
}

/* A badge picture this device already holds: the cache file's bytes, answered as the server would
   (200), when they decode. A file that does not is removed, under the cache lock, and the
   request is sent instead. False sends the request. */
static bool player_ach_job_cache_read(PlayerAchHttpJob *job, size_t *capacity) {
    PlayerRun *run = job->run;
    if (!job->cache_file[0] || !run->ach_badge_cache_lock) return false;
    uint8_t *bytes = NULL;
    size_t size = 0u;
    SDL_LockMutex(run->ach_badge_cache_lock);
    const PlayerAchBadgeCacheRead read =
        player_ach_badge_cache_read(job->cache_dir, job->cache_file, NK_ACH_BADGE_MAX_BYTES,
                                    player_ach_badge_decodes, NULL, &bytes, &size);
    SDL_UnlockMutex(run->ach_badge_cache_lock);
    const bool ok = read == PLAYER_ACH_BADGE_CACHE_HIT &&
                    player_ach_response_append(job, bytes, size, capacity);
    free(bytes);
    if (!ok) {
        free(job->response_body);
        job->response_body = NULL;
        job->response_body_size = 0u;
        *capacity = 0u;
        return false;
    }
    job->response_status = 200;
    return true;
}

/* Keeps a fetched badge that decodes in the cache folder (player_ach_badge_cache_write), unless
   Sign out cleared the folder since the request was made (the epoch moved), the switch went
   off, or the folder already holds PLAYER_ACH_BADGE_CACHE_FILES_MAX files. */
static void player_ach_job_cache_write(PlayerAchHttpJob *job) {
    PlayerRun *run = job->run;
    if (!job->cache_file[0] || !run->ach_badge_cache_lock ||
        !player_ach_badge_decodes((const uint8_t *)job->response_body, job->response_body_size,
                                  NULL))
        return;
    SDL_LockMutex(run->ach_badge_cache_lock);
    if (SDL_GetAtomicInt(&run->ach_badge_cache_epoch) == job->cache_epoch &&
        SDL_GetAtomicInt(&run->achievements_transport_open))
        (void)player_ach_badge_cache_write(job->cache_dir, job->cache_file,
                                           (const uint8_t *)job->response_body,
                                           job->response_body_size,
                                           PLAYER_ACH_BADGE_CACHE_FILES_MAX);
    SDL_UnlockMutex(run->ach_badge_cache_lock);
}

static int SDLCALL player_ach_http_thread_main(void *userdata) {
    PlayerAchHttpJob *job = (PlayerAchHttpJob *)userdata;
    PackageHttpOptions options = {job->user_agent, job->cancel};
    PackageHttpResponse response;
    unsigned char chunk[16384];
    memset(&response, 0, sizeof response);
    const char *method = job->post_data ? "POST" : "GET";
    size_t capacity = 0u;
    bool body_ok = true;
    /* UI regressions use files or a loopback server (#4760). */
    PlayerUiTestHttpRequest send = player_ui_test_achievements_transport();
    if (!send) send = package_builder_native_transport_request;
    if (!job->user_agent[0]) {
        /* No user agent in RetroAchievements' form: nothing is sent (nk_ach_user_agent). */
        job->response_status = NK_ACH_HTTP_CLIENT_ERROR;
        goto finished;
    }
    /* A badge this device already keeps is not asked for again. */
    if (job->badge && player_ach_job_cache_read(job, &capacity)) goto finished;
    if (!send(&options, job->url, job->badge ? NK_ACH_BADGE_HOST : NK_ACH_HOST, method,
              job->content_type[0] ? job->content_type : NULL,
              job->post_data, job->post_data_size, &response)) {
        /* A request the transport refused before sending is refused again the same way, so
           rc_client is told to give up, with the reason as its error text. */
        job->response_status = NK_ACH_HTTP_RETRY;
        if (response.refused) {
            job->response_status = NK_ACH_HTTP_CLIENT_ERROR;
            (void)player_ach_response_append(job, (const unsigned char *)response.refused,
                                             strlen(response.refused), &capacity);
        }
        goto finished;
    }
    /* The answer must come from where the request went: the API host for rc_client's requests,
       the badge's own URL on the media host for a badge. */
    if (!response.final_url ||
        !(job->badge ? nk_ach_badge_url_allowed(response.final_url) &&
                           strcmp(response.final_url, job->url) == 0
                     : nk_ach_url_allowed(response.final_url)) ||
        !response.read || !response.close ||
        (response.http_status >= 300 && response.http_status < 400) ||
        !package_http_type_matches(&response, job->badge ? "image/png" : "application/json") ||
        (response.has_content_length && response.content_length > job->body_max)) {
        job->response_status = NK_ACH_HTTP_CLIENT_ERROR;
        if (response.close) response.close(response.context);
        goto finished;
    }
    job->response_status = response.http_status;
    for (;;) {
        size_t received = 0u;
        if (!response.read(response.context, chunk, sizeof chunk, &received)) {
            body_ok = false;
            break;
        }
        if (received == 0u) break;
        if (!player_ach_response_append(job, chunk, received, &capacity)) {
            body_ok = false;
            break;
        }
    }
    response.close(response.context);
    if (response.has_content_length && response.content_length != job->response_body_size)
        body_ok = false;
    if (!body_ok) {
        job->response_status = NK_ACH_HTTP_RETRY;
        nk_secure_zero(job->response_body, job->response_body_size);
        job->response_body_size = 0u;
    }
    /* Kept only when it decodes, so a damaged answer is not read back in a later run. */
    if (job->badge && body_ok && job->response_status == 200) player_ach_job_cache_write(job);

finished:
    /* The last chunk read can hold the login reply's token. */
    nk_secure_zero(chunk, sizeof chunk);
    if (!job->response_body) {
        job->response_body = (char *)calloc(1u, 1u);
        if (!job->response_body) job->response_status = NK_ACH_HTTP_CLIENT_ERROR;
    }
    SDL_SetAtomicInt(&job->done, 1);
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_USER;
    event.user.code = PLAYER_ACH_HTTP_EVENT_CODE;
    event.user.data1 = job->run;
    (void)SDL_PushEvent(&event);
    return 0;
}

/* Open only while the user's switch is on, the credential store exists and the player is not
   closing: the default is closed. */
static void player_achievements_sync_transport(PlayerRun *run) {
    SDL_SetAtomicInt(&run->achievements_transport_open,
                     run->app.settings.achievements_enabled &&
                     !nk_offline() &&
                     run->app.achievements_store_available &&
                     !run->achievements_shutting_down ? 1 : 0);
}

static void player_ach_transport(void *context, const NkAchRequest *request,
                                 NkAchDone done, void *done_context) {
    PlayerRun *run = (PlayerRun *)context;
    NkAchResponse refusal = {NULL, 0u, NK_ACH_HTTP_CLIENT_ERROR};
    if (!done) return;
    /* Called inside the bridge's lock, on this thread or the frame service's: it reads the one
       flag player_achievements_sync_transport keeps, not the settings. */
    if (!run || !request || !request->url ||
        !SDL_GetAtomicInt(&run->achievements_transport_open)) {
        done(&refusal, done_context);
        return;
    }
    /* The bridge sends one request at a time (NkAchTransport), so the slot is free whenever it
       calls; a busy slot would be a broken contract, answered as a retry. */
    if (run->ach_http_job) {
        refusal.http_status = NK_ACH_HTTP_RETRY;
        done(&refusal, done_context);
        return;
    }
    /* The bridge passed the URL through its gate; the transport tells the two kinds apart by
       it and carries nothing else. */
    const bool badge = nk_ach_badge_url_allowed(request->url) && !request->post_data;
    if (!badge && !nk_ach_url_allowed(request->url)) {
        done(&refusal, done_context);
        return;
    }
    const size_t url_size = strlen(request->url);
    const size_t post_size = request->post_data ? strlen(request->post_data) : 0u;
    const size_t content_type_size = request->content_type ? strlen(request->content_type) : 0u;
    if (url_size >= 2048u || post_size > PLAYER_ACH_HTTP_BODY_MAX ||
        content_type_size >= sizeof(((PlayerAchHttpJob *)0)->content_type)) {
        done(&refusal, done_context);
        return;
    }
    PlayerAchHttpJob *job = (PlayerAchHttpJob *)calloc(1u, sizeof(*job));
    if (!job) {
        refusal.http_status = NK_ACH_HTTP_RETRY;
        done(&refusal, done_context);
        return;
    }
    job->run = run;
    job->badge = badge;
    job->body_max = badge ? NK_ACH_BADGE_MAX_BYTES : PLAYER_ACH_HTTP_BODY_MAX;
    if (badge && run->ach_badge_dir[0]) {
        /* The file is named from the URL's last part, which the gate allows only as a badge
           name and ".png" or "_lock.png", through nk_achievement_badge_file_name: no separator
           or dot from the server reaches it, no Windows device name is formed, and names that
           differ only in case stay apart. */
        const char *leaf = request->url + sizeof NK_ACH_BADGE_URL_PREFIX - 1u;
        char name[NK_ACH_BADGE_NAME_MAX];
        size_t length = 0u;
        while (length + 1u < sizeof name && leaf[length] && leaf[length] != '.' &&
               leaf[length] != '_') {
            name[length] = leaf[length];
            length++;
        }
        name[length] = '\0';
        const bool locked = strcmp(leaf + length, "_lock.png") == 0;
        if (!nk_achievement_badge_file_name(name, locked, job->cache_file,
                                            sizeof job->cache_file))
            job->cache_file[0] = '\0';
        snprintf(job->cache_dir, sizeof job->cache_dir, "%s", run->ach_badge_dir);
        job->cache_epoch = SDL_GetAtomicInt(&run->ach_badge_cache_epoch);
    }
    snprintf(job->user_agent, sizeof job->user_agent, "%s", run->achievements_user_agent);
    job->cancel = run->ach_http_cancel;
    job->done_callback = done;
    job->done_context = done_context;
    snprintf(job->url, sizeof job->url, "%s", request->url);
    if (content_type_size) snprintf(job->content_type, sizeof job->content_type, "%s",
                                    request->content_type);
    if (request->post_data) {
        job->post_data = (char *)malloc(post_size + 1u);
        if (!job->post_data) {
            free(job);
            refusal.http_status = NK_ACH_HTTP_RETRY;
            done(&refusal, done_context);
            return;
        }
        memcpy(job->post_data, request->post_data, post_size + 1u);
        job->post_data_size = post_size;
    }
    run->ach_http_job = job;
    job->thread = SDL_CreateThread(player_ach_http_thread_main, "ra-http", job);
    if (!job->thread) {
        run->ach_http_job = NULL;
        nk_secure_zero(job->post_data, job->post_data_size);
        free(job->post_data);
        free(job);
        refusal.http_status = NK_ACH_HTTP_RETRY;
        done(&refusal, done_context);
    }
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Exercise the badge worker and its cache without starting a game. */
static const NkAchRequest test_badge = {NK_ACH_BADGE_URL_PREFIX "12345.png", NULL, NULL};

static void test_badge_reply(const NkAchResponse *reply, void *again) {
    printf("[PLAYER_UI_TEST] badge_reply=%d bytes=%zu\n", reply->http_status, reply->body_length);
    if (again) player_ach_transport(again, &test_badge, test_badge_reply, NULL);
}
#endif

static void player_ach_http_poll(PlayerRun *run) {
    if (!run) return;
    SDL_LockMutex(run->achievements_lock);
    PlayerAchHttpJob *job = run->ach_http_job;
    if (job && SDL_GetAtomicInt(&job->done)) {
        if (job->thread) SDL_WaitThread(job->thread, NULL);
        run->ach_http_job = NULL;
        NkAchResponse response = {job->response_body, job->response_body_size,
                                  job->response_status};
        if (job->done_callback) job->done_callback(&response, job->done_context);
        nk_secure_zero(job->post_data, job->post_data_size);
        nk_secure_zero(job->response_body, job->response_body_size);
        free(job->post_data);
        free(job->response_body);
        free(job);
    }
    SDL_UnlockMutex(run->achievements_lock);
}

static void player_ach_lock_enter(void *context) { SDL_LockMutex((SDL_Mutex *)context); }
static void player_ach_lock_leave(void *context) { SDL_UnlockMutex((SDL_Mutex *)context); }

/* The bridge and its lock, made together: SDL's mutex is recursive, as the bridge asks. */
static bool player_achievements_create(PlayerRun *run) {
    if (run->achievements) return true;
    if (!run->achievements_lock) run->achievements_lock = SDL_CreateMutex();
    if (!run->achievements_lock) return false;
    if (!run->ach_badge_cache_lock) run->ach_badge_cache_lock = SDL_CreateMutex();
    if (!run->ach_badge_cache_lock) return false;
    /* NULL (no memory, or no native transport) leaves shutdown waiting for a request, as it
       did before. */
    if (!run->ach_http_cancel) run->ach_http_cancel = package_http_cancel_create();
    /* <data>/achievements-badges, made only when a picture is kept. Unknown: nothing is
       cached, and each badge is fetched once per run. */
    char data_root[NK_MAX_PATH];
    run->ach_badge_dir[0] = '\0';
    if (nk_platform_get_app_data_dir(data_root, sizeof data_root)) {
        const int n = snprintf(run->ach_badge_dir, sizeof run->ach_badge_dir, "%s%c%s",
                               data_root, nk_platform_path_separator(), PLAYER_ACH_BADGE_DIR);
        if (n <= 0 || (size_t)n >= sizeof run->ach_badge_dir) run->ach_badge_dir[0] = '\0';
    }
    /* A write a crash or power cut interrupted left a ".part" file: it goes, so it does not
       count toward the folder's limit. No request is on its way yet. */
    if (run->ach_badge_dir[0]) (void)player_ach_badge_cache_open(run->ach_badge_dir);
    /* The user agent RetroAchievements documents for a client: this player, its version, the
       operating system and rcheevos (nk_ach_user_agent). Without one nothing starts. */
    char system[NK_ACH_USER_AGENT_SYSTEM_MAX];
    if (!nk_platform_os_description(system, sizeof system)) system[0] = '\0';
    if (!nk_ach_user_agent(NK_PLAYER_VERSION, system, run->achievements_user_agent,
                           sizeof run->achievements_user_agent)) {
        fprintf(stderr, "[PLAYER] RetroAchievements: no user agent in RetroAchievements' form "
                        "for version %s\n", NK_PLAYER_VERSION);
        return false;
    }
    run->achievements = nk_ach_create(NULL, player_ach_transport, run);
    if (!run->achievements) return false;
    const NkAchLock lock = {run->achievements_lock, player_ach_lock_enter,
                            player_ach_lock_leave};
    nk_ach_set_lock(run->achievements, &lock);
    return true;
}

/* The offline unlock queue: <app data>/achievements/unlock-queue.bin in the user's private
   folder. The bridge owns its format, its account tag and its reading and writing
   (nk_achievements.h); the file holds no account name and no token. */
static bool player_ach_queue_path(char *path, size_t path_size) {
    char data_root[NK_MAX_PATH];
    char directory[NK_MAX_PATH];
    const char separator = nk_platform_path_separator();
    if (!path || path_size == 0u ||
        !nk_platform_get_app_data_dir(data_root, sizeof data_root)) return false;
    int n = snprintf(directory, sizeof directory, "%s%cachievements", data_root, separator);
    if (n <= 0 || (size_t)n >= sizeof directory ||
        !nk_platform_mkdir_p_private(directory)) return false;
    n = snprintf(path, path_size, "%s%cunlock-queue.bin", directory, separator);
    return n > 0 && (size_t)n < path_size;
}

static bool player_achievements_save_queue(PlayerRun *run) {
    char path[NK_MAX_PATH];
    return run && run->achievements && player_ach_queue_path(path, sizeof path) &&
           nk_ach_save_queue_file(run->achievements, path);
}

/* After a factory reset nothing is saved (player_shutdown): the data folder was moved aside,
   and writing the queue would make it again with the old account's unlocks in it. */
static bool player_achievements_queue_saves_allowed(const PlayerRun *run) {
    return run && run->achievements_queue_writable && !run->app.factory_reset_done;
}

static void player_achievements_save_queue_or_report(PlayerRun *run);

/* Reads the saved queue once, before any sign-in. Whatever could not be loaded is said in the
   log and kept as a notice for the status line; a file that could not be read is kept, never
   written over (nk_ach_load_queue_file). */
static void player_achievements_load_queue(PlayerRun *run) {
    char path[NK_MAX_PATH];
    char *notice = run->achievements_queue_notice;
    const size_t notice_size = sizeof run->achievements_queue_notice;
    notice[0] = '\0';
    if (!player_ach_queue_path(path, sizeof path)) {
        snprintf(notice, notice_size, "The offline unlock queue folder is unavailable.");
        fprintf(stderr, "[PLAYER] RetroAchievements: %s\n", notice);
        return;
    }
    NkAchQueueLoad report;
    const bool loaded = nk_ach_load_queue_file(run->achievements, path, &report);
    /* A folder that returns after a failed load may still hold unsent unlocks. */
    run->achievements_queue_writable = loaded || report.kept_aside;
    if (report.unreadable && report.kept_aside) {
        snprintf(notice, notice_size, NK_UI_STR(ACHIEVEMENTS_QUEUE_KEPT), report.kept_suffix);
    } else if (!loaded) {
        snprintf(notice, notice_size, "A saved offline unlock queue could not be read; it is "
                                      "left untouched and nothing is saved over it now.");
    }
    if (notice[0]) fprintf(stderr, "[PLAYER] RetroAchievements: %s\n", notice);
}

/* A status the sign-in comes to rest on, followed once by what the queue's load had to say. */
static void player_achievements_rest_status(PlayerRun *run, const char *text) {
    PlayerApp *app = &run->app;
    char *status = app->achievements_status;
    const size_t capacity = sizeof(app->achievements_status);
    nk_shared_text_copy(status, capacity, text, NK_SHARED_TEXT_COPY_TRUNCATE);
    if (run->achievements_queue_notice[0]) {
        const size_t used = strlen(status);
        if (used + 1u < capacity) {
            status[used] = ' ';
            nk_shared_text_copy(status + used + 1u, capacity - used - 1u,
                                run->achievements_queue_notice, NK_SHARED_TEXT_COPY_TRUNCATE);
        }
        run->achievements_queue_notice[0] = '\0';
    }
}

/* Each row's picture: the decoded badge for its state (locked rows the "_lock" one), or none,
   and the page draws its own icon. */
static void player_achievements_attach_badges(PlayerRun *run) {
    PlayerApp *app = &run->app;
    for (size_t i = 0u; i < app->achievements_list_count; i++) {
        PlayerAchievementRow *row = &app->achievements_list[i];
        const size_t k = row->badge_name[0]
                             ? player_ach_badge_find(run->ach_badges, PLAYER_ACH_BADGE_SLOTS,
                                                     row->badge_name, !row->unlocked)
                             : PLAYER_ACH_BADGE_SLOTS;
        row->badge = k < PLAYER_ACH_BADGE_SLOTS &&
                             run->ach_badges[k].state == PLAYER_ACH_BADGE_SHOWN
                         ? &run->ach_badge_images[k]
                         : NULL;
    }
}

/* A row holds the bridge's whole display text (already cut at a whole UTF-8 character by
   ach_copy_text), so it is copied, never cut again here. */
_Static_assert(PLAYER_ACHIEVEMENT_TITLE_MAX >= NK_ACH_DISPLAY_TITLE_MAX,
               "a row holds the bridge's whole title");
_Static_assert(PLAYER_ACHIEVEMENT_DESCRIPTION_MAX >= NK_ACH_DISPLAY_DESCRIPTION_MAX,
               "a row holds the bridge's whole description");
_Static_assert(PLAYER_ACHIEVEMENT_BADGE_NAME_MAX >= NK_ACH_BADGE_NAME_MAX,
               "a row holds the bridge's whole badge name");
_Static_assert(sizeof(((PlayerApp *)0)->achievements_account) >= NK_ACH_DISPLAY_NAME_MAX,
               "the account row holds the whole display name (nk_ach_display_name)");

/* A new list (a game's rows, or none): the pictures it does not use leave their slots, so the
   next game's page has room for its own; they stay in the badge folder, and a page that wants
   one again reads it from this device. */
static void player_achievements_release_badges(PlayerRun *run) {
    bool released[PLAYER_ACH_BADGE_SLOTS];
    if (!player_ach_badges_release_unused(run->ach_badges, PLAYER_ACH_BADGE_SLOTS,
                                          run->app.achievements_list,
                                          run->app.achievements_list_count, released))
        return;
    for (size_t i = 0u; i < PLAYER_ACH_BADGE_SLOTS; i++)
        if (released[i]) nk_ui_image_free(&run->ach_badge_images[i]);
}

static void player_achievements_refresh_list(PlayerRun *run) {
    if (!run || !run->achievements) return;
    PlayerApp *app = &run->app;
    /* Static: a set's rows are larger than a frame's stack should hold. */
    static NkAchAchievement entries[PLAYER_ACHIEVEMENTS_LIST_MAX];
    size_t total = 0u;
    const size_t count = nk_ach_copy_achievement_list(
        run->achievements, entries, PLAYER_ACHIEVEMENTS_LIST_MAX, &total);
    NkAchProgress progress;
    (void)nk_ach_copy_progress(run->achievements, &progress);
    memset(app->achievements_list, 0, sizeof app->achievements_list);
    for (size_t i = 0u; i < count; i++) {
        PlayerAchievementRow *row = &app->achievements_list[i];
        memcpy(row->title, entries[i].title, sizeof(entries[i].title));
        row->title[sizeof(row->title) - 1u] = '\0';
        snprintf(row->description, sizeof row->description, "%s", entries[i].description);
        snprintf(row->badge_name, sizeof row->badge_name, "%s", entries[i].badge_name);
        row->points = entries[i].points;
        row->unlocked = entries[i].unlocked_softcore;
    }
    app->achievements_list_count = count;
    app->achievements_list_total = total;
    app->achievements_unlocked = progress.unlocked;
    app->achievements_points_unlocked = progress.points_unlocked;
    app->achievements_points_total = progress.points_total;
    app->achievements_list_loaded = true;
    snprintf(app->achievements_list_disc_id, sizeof app->achievements_list_disc_id,
             "%s", run->achievements_disc_id);
    player_achievements_release_badges(run);
    player_achievements_attach_badges(run);
}

static void player_achievements_clear_list(PlayerRun *run) {
    if (!run) return;
    run->app.achievements_list_loaded = false;
    run->app.achievements_list_disc_id[0] = '\0';
    run->app.achievements_list_count = 0u;
    run->app.achievements_list_total = 0u;
    run->app.achievements_unlocked = 0u;
    run->app.achievements_points_unlocked = 0u;
    run->app.achievements_points_total = 0u;
    memset(run->app.achievements_list, 0, sizeof run->app.achievements_list);
    player_achievements_release_badges(run);
}

/* The badges this run decoded go, and so do the rows' pointers to them. */
static void player_achievements_forget_badges(PlayerRun *run) {
    for (size_t i = 0u; i < run->app.achievements_list_count; i++)
        run->app.achievements_list[i].badge = NULL;
    for (size_t i = 0u; i < PLAYER_ACH_BADGE_SLOTS; i++)
        nk_ui_image_free(&run->ach_badge_images[i]);
    memset(run->ach_badges, 0, sizeof run->ach_badges);
}

/* Sign out: the badge pictures this device keeps show which games the account played, so they go
   with the account. A cache write still on its way sees the epoch move and is not made. */
static void player_achievements_clear_badge_cache(PlayerRun *run) {
    player_achievements_forget_badges(run);
    if (!run->ach_badge_dir[0] || !run->ach_badge_cache_lock) return;
    SDL_AddAtomicInt(&run->ach_badge_cache_epoch, 1);
    SDL_LockMutex(run->ach_badge_cache_lock);
    if (!nk_platform_remove_tree(run->ach_badge_dir, NULL))
        fprintf(stderr, "[PLAYER] RetroAchievements: the badge pictures folder could not be "
                        "removed at sign-out\n");
    SDL_UnlockMutex(run->ach_badge_cache_lock);
}

/* One step of the badge pictures, each frame: decodes the answer the bridge holds, then asks
   for the next badge the page lacks, one at a time. Each row's own state first (a locked row's
   "_lock" picture), then the unlocked picture of each locked row, which the in-game toast shows
   when it unlocks (player_ach_badge_next). Each badge is asked for once while a game's list
   uses it (a new list frees the slots it does not use, and the badge folder answers a picture
   asked for again); one that fails, or is refused, keeps the page's own icon, and the first
   failure is logged. Nothing is asked while the switch is off,
   nobody is signed in or no game is loaded (nk_ach_request_badge). */
static void player_achievements_pump_badges(PlayerRun *run) {
    PlayerApp *app = &run->app;
    NkAchBadge answer;
    const bool answered = nk_ach_take_badge(run->achievements, &answer);
    if (answered) {
        const size_t k = player_ach_badge_find(run->ach_badges, PLAYER_ACH_BADGE_SLOTS,
                                               answer.name, answer.locked);
        if (k < PLAYER_ACH_BADGE_SLOTS && run->ach_badges[k].state == PLAYER_ACH_BADGE_ASKED) {
            PlayerAchBadgeSlot *badge = &run->ach_badges[k];
            const char *why = answer.why;
            if (answer.ok) {
                /* Decoded only within a badge's limits, checked from the header first. */
                const NkUiImageLimits limits = {NK_ACH_BADGE_MAX_BYTES, NK_ACH_BADGE_MAX_SIDE,
                                                NK_ACH_BADGE_MAX_SIDE};
                const NkUiImageStatus status = nk_ui_image_decode_png(
                    answer.png, answer.size, &limits, &run->ach_badge_images[k]);
                if (status == NK_UI_IMAGE_OK) badge->state = PLAYER_ACH_BADGE_SHOWN;
                else why = nk_ui_image_status_name(status);
            }
            if (badge->state != PLAYER_ACH_BADGE_SHOWN) {
                badge->state = PLAYER_ACH_BADGE_FAILED;
                if (!run->ach_badge_failure_logged) {
                    run->ach_badge_failure_logged = true;
                    fprintf(stderr, "[PLAYER] RetroAchievements: badge %s%s is not shown (%s); "
                                    "the page draws its own icon. Later badge failures this run "
                                    "are not logged\n",
                            answer.name, answer.locked ? "_lock" : "", why);
                }
            }
            player_achievements_attach_badges(run);
        }
        nk_ach_badge_free(&answer);
    } else if (!nk_ach_badge_pending(run->achievements)) {
        /* An answer the switch, the game or the account dropped on its way: that badge was not
           tried, and may be asked for again. */
        for (size_t i = 0u; i < PLAYER_ACH_BADGE_SLOTS; i++)
            if (run->ach_badges[i].state == PLAYER_ACH_BADGE_ASKED)
                memset(&run->ach_badges[i], 0, sizeof run->ach_badges[i]);
    }
    if (!app->achievements_list_loaded || nk_ach_badge_pending(run->achievements)) return;
    size_t row = 0u;
    bool locked = false;
    if (!player_ach_badge_next(app->achievements_list, app->achievements_list_count,
                               run->ach_badges, PLAYER_ACH_BADGE_SLOTS, &row, &locked))
        return;
    const size_t k = player_ach_badge_free_slot(run->ach_badges, PLAYER_ACH_BADGE_SLOTS);
    if (k == PLAYER_ACH_BADGE_SLOTS) {
        /* Every slot holds a picture this game's page uses (a new list releases the rest): the
           page keeps its own icons for the others, and says so once. */
        if (!run->ach_badge_slots_full_logged) {
            run->ach_badge_slots_full_logged = true;
            fprintf(stderr, "[PLAYER] RetroAchievements: all %u badge picture slots are in use; "
                            "the page draws its own icon for the other badges\n",
                    (unsigned)PLAYER_ACH_BADGE_SLOTS);
        }
        return;
    }
    /* Nothing may be sent now: the page keeps its own icons. */
    if (!nk_ach_request_badge(run->achievements, app->achievements_list[row].badge_name, locked))
        return;
    PlayerAchBadgeSlot *slot = &run->ach_badges[k];
    memset(slot, 0, sizeof *slot);
    memmove(slot->name, app->achievements_list[row].badge_name, sizeof(slot->name));
    slot->name[sizeof(slot->name) - 1u] = '\0';
    slot->locked = locked;
    slot->state = PLAYER_ACH_BADGE_ASKED;
}

static void player_achievements_save_queue_or_report(PlayerRun *run) {
    if (!run || !run->achievements || !player_achievements_queue_saves_allowed(run) ||
        player_achievements_save_queue(run)) return;
    player_app_set_achievements_start_status(&run->app, NULL);
    snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
             "The offline unlock queue could not be saved to this device.");
}

/* The user's Sign out, once the credential is gone: the session ends, the unlocks still
   waiting are discarded and the queue file is rewritten. The queue was that account's, and
   nothing of a signed-out account stays on this device. */
static void player_achievements_end_account(PlayerRun *run, bool credential_removed) {
    if (!run) return;
    if (!credential_removed) {
        /* The account is still the stored one: its records stay for its next session. */
        if (run->achievements) nk_ach_logout(run->achievements);
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Sign-out could not remove the token from Credential Manager.");
        return;
    }
    const size_t discarded = run->achievements ? nk_ach_sign_out(run->achievements) : 0u;
    player_achievements_clear_badge_cache(run);
    if (discarded) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Signed out. %u unsent unlock%s discarded.", (unsigned)discarded,
                 discarded == 1u ? " was" : "s were");
    } else {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Signed out.");
    }
    if (discarded) player_achievements_save_queue_or_report(run);
}

/* Events the bridge dropped because more arrived than its queue holds before this player read
   them (the oldest go first, nk_ach_take_events): logged once per change, by the counter's name,
   and said on the status line, so a missed unlock notice or error is never silent. */
static void player_achievements_report_dropped_events(PlayerRun *run) {
    const uint32_t dropped = nk_ach_events_dropped(run->achievements);
    if (dropped == run->achievements_events_dropped_seen) return;
    const uint32_t newly = dropped - run->achievements_events_dropped_seen;
    run->achievements_events_dropped_seen = dropped;
    fprintf(stderr, "[PLAYER] RetroAchievements: nk_ach_events_dropped=%u (%u more): notices "
                    "arrived faster than they were read and the oldest were dropped\n",
            (unsigned)dropped, (unsigned)newly);
    PlayerApp *app = &run->app;
    char status[sizeof app->achievements_status];
    snprintf(status, sizeof status, "%s", app->achievements_status);
    char note[96];
    snprintf(note, sizeof note, "%u RetroAchievements notice%s could not be shown.",
             (unsigned)newly, newly == 1u ? "" : "s");
    const size_t room = sizeof app->achievements_status - strlen(note) - 2u;
    player_app_set_achievements_start_status(app, NULL);
    snprintf(app->achievements_status, sizeof app->achievements_status, "%.*s%s%s",
             player_utf8_fit(status, room), status, status[0] ? " " : "", note);
}

/* v0.0.4 read the wrong memory in a game that achievements don't work in (#5659), so an unlock it
   saved for one was not earned: it leaves the queue unsent (#5693). A game whose disc image cannot
   be read now has no hash to find its unlocks by; it is tried again before the next send. */
static void player_achievements_drop_unsupported(PlayerRun *run, uint64_t now_ms) {
    if (now_ms < run->achievements_unsupported_check_ms) return;
    uint64_t slowest_failure_ms = 0u;
    for (int i = 0; i < run->app.game_count; i++) {
        if (!player_app_achievements_unsupported(&run->app, i)) continue;
        const GameRecord *game = &run->app.games[i];
        if (!run->achievements_unsupported_hash[0] ||
            strcmp(run->achievements_unsupported_iso, game->iso_path) != 0) {
            const uint64_t read_from_ms = SDL_GetTicks();
            if (player_ui_test_disc_fails_slowly() ||
                !nk_ach_psp_hash_iso(game->iso_path, run->achievements_unsupported_hash)) {
                const uint64_t took_ms = SDL_GetTicks() - read_from_ms;
                if (took_ms > slowest_failure_ms) slowest_failure_ms = took_ms;
                continue;
            }
            snprintf(run->achievements_unsupported_iso, sizeof run->achievements_unsupported_iso,
                     "%s", game->iso_path);
        }
        const size_t dropped = nk_ach_drop_pending_game(run->achievements,
                                                        run->achievements_unsupported_hash);
        if (dropped) {
            fprintf(stderr, "[PLAYER] RetroAchievements: %u saved unlock%s of %s dropped, not "
                            "sent: achievements don't work in this game yet\n",
                    (unsigned)dropped, dropped == 1u ? "" : "s", game->disc_id);
        }
    }
    run->achievements_unsupported_wait_ms =
        player_ach_unsupported_wait_ms(run->achievements_unsupported_wait_ms, slowest_failure_ms);
    /* Counted from the end of the look: a read that fails slowly can outlast the wait. */
    run->achievements_unsupported_check_ms = SDL_GetTicks() + run->achievements_unsupported_wait_ms;
    player_ui_test_report_unsupported_look(run->achievements_unsupported_wait_ms);
}

/* Sends the saved unlock that is due. The look comes right before each send, on whatever schedule
   the sends are, unless the last look took so long that the next one waits. */
static void player_achievements_replay_saved(PlayerRun *run) {
    const uint64_t now_ms = SDL_GetTicks();
    if (!nk_ach_replay_due(run->achievements, now_ms)) return;
    player_achievements_drop_unsupported(run, now_ms);
    /* The time after the look: the next try counts from this one. */
    nk_ach_replay_pending_unlocks(run->achievements, SDL_GetTicks());
}

static bool player_run_sign_in_pending(const PlayerRun *run) {
    return run != NULL && run->achievements_login_pending;
}

static size_t player_run_unsent_unlocks(const PlayerRun *run) {
    return run != NULL ? nk_ach_pending_unlock_count(run->achievements) : 0u;
}

static void player_achievements_collect_events(PlayerRun *run) {
    if (!run || !run->achievements) return;
    PlayerApp *app = &run->app;
    if (app->achievements_sign_in_abandoned) {
        /* Cancel or Back on the sign-in form while its SIGN IN was on its way. One with the
           stored token goes on (#5920): the form did not start it. */
        app->achievements_sign_in_abandoned = false;
        if (run->achievements_login_pending && run->achievements_login_from_form &&
            !run->achievements_signout_pending && !run->achievements_login_abandoned) {
            run->achievements_login_abandoned = true;
            nk_ach_logout(run->achievements);
            player_app_set_achievements_start_status(app, NULL);
            snprintf(app->achievements_status, sizeof app->achievements_status,
                     "Sign-in canceled.");
        }
    }
    NkAchEvent events[NK_ACH_EVENT_QUEUE];
    size_t count;
    while ((count = nk_ach_take_events(run->achievements, events,
                                       NK_ACH_EVENT_QUEUE)) != 0u) {
        for (size_t i = 0u; i < count; i++) {
            const NkAchEvent *event = &events[i];
            /* The line this event writes is newer than the start's. A set that loads for a
               channel stopped meanwhile writes none. */
            if (event->kind != NK_ACH_EVENT_QUEUE_CHANGED &&
                (event->kind != NK_ACH_EVENT_GAME_LOADED || run->guest_memory_channel_active))
                player_app_set_achievements_start_status(app, NULL);
            switch (event->kind) {
            case NK_ACH_EVENT_LOGIN_OK: {
                run->achievements_login_pending = false;
                if (run->achievements_login_abandoned) {
                    /* Cancelled: the token it brought is neither stored nor used. */
                    run->achievements_login_abandoned = false;
                    nk_ach_logout(run->achievements);
                    app->achievements_signed_in = false;
                    app->achievements_account[0] = '\0';
                    snprintf(app->achievements_status, sizeof app->achievements_status,
                             "Sign-in canceled.");
                    break;
                }
                if (run->achievements_signout_pending) {
                    /* Tried again: an account whose token is still stored keeps its records. */
                    player_achievements_end_account(run, player_ach_credential_delete());
                    run->achievements_signout_pending = false;
                    app->achievements_signed_in = false;
                    app->achievements_account[0] = '\0';
                    break;
                }
                if (!app->settings.achievements_enabled) {
                    nk_ach_logout(run->achievements);
                    app->achievements_signed_in = false;
                    app->achievements_account[0] = '\0';
                    snprintf(app->achievements_status, sizeof app->achievements_status,
                             "RetroAchievements is off.");
                    break;
                }
                char username[256] = "";
                char token[1024] = "";
                const bool have_user = nk_ach_copy_user_name(run->achievements, username,
                                                              sizeof username);
                const bool have_token = nk_ach_copy_user_token(run->achievements, token,
                                                                sizeof token);
                const bool stored = have_user && have_token &&
                    player_ach_credential_write(username, token);
                nk_secure_zero(token, sizeof token);
                if (!stored) {
                    nk_ach_logout(run->achievements);
                    app->achievements_signed_in = false;
                    app->achievements_account[0] = '\0';
                    snprintf(app->achievements_status, sizeof app->achievements_status,
                             "Windows Credential Manager could not store the "
                             "RetroAchievements token.");
                } else {
                    app->achievements_signed_in = true;
                    /* The sign-in form, if it asked, has done its work. */
                    player_app_close_achievements_sign_in(app);
                    nk_ach_display_name(username, app->achievements_account,
                                        sizeof app->achievements_account);
                    player_achievements_rest_status(run, "Signed in.");
                    if (player_app_restart_would_track(app) && !run->guest_memory_channel_active)
                        player_app_set_achievements_start_status(
                            app, "Signed in. Restart this game to start tracking.");
                    run->achievements_unsupported_check_ms = 0u;
                    run->achievements_unsupported_wait_ms = 0u;
                    player_achievements_replay_saved(run);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
                    if (getenv("NK_UI_TEST_BADGE") && getenv("NK_UI_TEST_HTTP_PORT"))
                        player_ach_transport(run, &test_badge, test_badge_reply, run);
#endif
                }
                nk_secure_zero(username, sizeof username);
                break;
            }
            case NK_ACH_EVENT_LOGIN_FAILED:
            case NK_ACH_EVENT_LOGIN_UNREACHABLE:
                run->achievements_login_pending = false;
                if (run->achievements_login_abandoned) {
                    /* Its own nk_ach_logout ended it: "Sign-in canceled." stays. */
                    run->achievements_login_abandoned = false;
                } else if (run->achievements_signout_pending) {
                    run->achievements_signout_pending = false;
                    player_achievements_end_account(run, player_ach_credential_delete());
                } else if (!app->settings.achievements_enabled) {
                    /* The switch was turned off while this sign-in was on its way (its
                       nk_ach_logout aborted it): "RetroAchievements is off." stays, and the
                       bridge tries nothing again. */
                } else if (event->kind == NK_ACH_EVENT_LOGIN_UNREACHABLE) {
                    /* The stored token was not refused: player_frame_begin signs in with it
                       again when the bridge says it is due. No password is asked. */
                    player_achievements_rest_status(
                        run, "RetroAchievements could not be reached. Sign-in is tried again "
                             "by itself.");
                } else {
                    player_achievements_rest_status(
                        run, "Sign-in failed. Check the account or connection.");
                }
                app->achievements_signed_in = false;
                app->achievements_account[0] = '\0';
                break;
            case NK_ACH_EVENT_UNLOCKS_DISCARDED:
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "%u saved unlock%s of another account %s discarded, not sent.",
                         event->count, event->count == 1u ? "" : "s",
                         event->count == 1u ? "was" : "were");
                fprintf(stderr, "[PLAYER] RetroAchievements: %s\n", app->achievements_status);
                player_achievements_save_queue_or_report(run);
                break;
            case NK_ACH_EVENT_GAME_LOADED:
                player_achievements_refresh_list(run);
                /* A channel stopped meanwhile keeps its own reason on the status line: no
                   frame reaches these achievements. */
                if (run->guest_memory_channel_active) {
                    snprintf(app->achievements_status, sizeof app->achievements_status,
                             "%u achievements available.", event->count);
                    /* The game's notice that its achievements are active, with what this
                       account has unlocked of them (nk_guest_memory_notification_set_loaded):
                       RetroAchievements asks clients to say so. */
                    const char *game = event->title[0] ? event->title : "This game";
                    char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
                    snprintf(toast, sizeof toast,
                             NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED "%.*s\n%u\n%u",
                             player_utf8_fit(game, 140u), game,
                             (unsigned)app->achievements_unlocked, (unsigned)event->count);
                    (void)nk_platform_guest_memory_channel_notify(&run->guest_memory_channel,
                                                                  toast);
                }
                break;
            case NK_ACH_EVENT_GAME_FAILED: {
                player_achievements_clear_list(run);
                /* No set, so nothing to evaluate: the guest stops waiting for this player at
                   each VBLANK. */
                player_achievements_end_frames(run);
                /* rc_client's own reason: no set for this game, or a server that could not be
                   reached, are different things. */
                const char *reason = event->message[0] ? event->message : "no reason was given.";
                char status[sizeof app->achievements_start_status];
                snprintf(status, sizeof status, "The achievement set could not be loaded: %.*s",
                         player_utf8_fit(reason, 150u), reason);
                player_app_set_achievements_start_status(app, status);
                break;
            }
            case NK_ACH_EVENT_UNLOCKED: {
                /* The title, its points and its badge name, one to a line
                   (nk_guest_memory_notification_unlock); the runtime's toast shows the badge
                   when this device keeps its picture. */
                char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
                snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED "%.*s\n%u\n%s",
                         player_utf8_fit(event->title, 140u), event->title,
                         (unsigned)event->points, event->badge_name);
                if (run->guest_memory_channel_active) {
                    (void)nk_platform_guest_memory_channel_notify(&run->guest_memory_channel,
                                                                  toast);
                }
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "Unlocked: %.*s", player_utf8_fit(event->title, 150u), event->title);
                player_achievements_refresh_list(run);
                player_achievements_save_queue_or_report(run);
                break;
            }
            case NK_ACH_EVENT_SET_COMPLETED: {
                /* Every achievement of the game's set is unlocked: the runtime's toast says so
                   with the game's title (nk_guest_memory_notification_set_completed). */
                const char *game = event->title[0] ? event->title : "This game";
                char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
                snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED "%.*s",
                         player_utf8_fit(game, 140u), game);
                if (run->guest_memory_channel_active) {
                    (void)nk_platform_guest_memory_channel_notify(&run->guest_memory_channel,
                                                                  toast);
                }
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "Set completed: %.*s", player_utf8_fit(game, 150u), game);
                break;
            }
            case NK_ACH_EVENT_DISCONNECTED:
                player_achievements_save_queue_or_report(run);
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "Offline. Unlocks are waiting to sync.");
                break;
            case NK_ACH_EVENT_RECONNECTED:
                player_achievements_save_queue_or_report(run);
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "Connected. Pending unlocks synced.");
                break;
            case NK_ACH_EVENT_QUEUE_CHANGED:
                player_achievements_save_queue_or_report(run);
                break;
            case NK_ACH_EVENT_UNLOCK_REFUSED:
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "RetroAchievements refused a saved unlock; it left the offline queue.");
                player_achievements_save_queue_or_report(run);
                break;
            case NK_ACH_EVENT_QUEUE_FULL:
                player_achievements_save_queue_or_report(run);
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "The offline unlock queue is full; this unlock may not sync.");
                break;
            case NK_ACH_EVENT_DISABLED:
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "An achievement was disabled because its memory range is unavailable.");
                break;
            case NK_ACH_EVENT_SERVER_ERROR:
                snprintf(app->achievements_status, sizeof app->achievements_status,
                         "RetroAchievements returned an error; pending progress is kept.");
                break;
            default:
                break;
            }
        }
    }
    player_achievements_report_dropped_events(run);
}

/* Signs in with the token the credential store holds. No password is asked or needed. */
static void player_achievements_sign_in_stored(PlayerRun *run) {
    PlayerApp *app = &run->app;
    char username[256] = "";
    char token[1024] = "";
    if (!player_ach_credential_read(username, sizeof username, token, sizeof token)) {
        app->achievements_signed_in = false;
        player_achievements_rest_status(run, "Sign in to connect.");
        return;
    }
    /* The credential store's name is shown as the server's would be: cleaned and cut to fit. */
    nk_ach_display_name(username, app->achievements_account, sizeof app->achievements_account);
    app->achievements_signed_in = false;
    run->achievements_login_pending =
        nk_ach_begin_login(run->achievements, username, token);
    run->achievements_login_from_form = false;
    nk_secure_zero(token, sizeof token);
    nk_secure_zero(username, sizeof username);
    snprintf(app->achievements_status, sizeof app->achievements_status,
             run->achievements_login_pending ? "Signing in."
                                             : "Sign-in could not start.");
}

static void player_achievements_start(PlayerRun *run) {
    if (!run) return;
    PlayerApp *app = &run->app;
    player_achievements_sync_transport(run);
    if (!app->settings.achievements_enabled || nk_offline()) return;
    if (!app->achievements_store_available) {
        snprintf(app->achievements_status, sizeof app->achievements_status, "%s",
                 player_achievements_unavailable());
        return;
    }
    if (!player_achievements_create(run)) {
        snprintf(app->achievements_status, sizeof app->achievements_status,
                 "RetroAchievements could not initialize.");
        return;
    }
    nk_ach_set_online(run->achievements, true);
    if (!run->achievements_queue_load_checked) {
        run->achievements_queue_load_checked = true;
        player_achievements_load_queue(run);
    }
    player_achievements_sign_in_stored(run);
}

/* The sign-in form's SIGN IN (#1316). RetroAchievements has no browser or OAuth sign-in for other
   clients, so the launcher's own form (scr_settings.c, player_ui_nk.c) takes the username and the
   password. The password passes through here once: taken out of the form (which wipes its copy),
   handed to the one sign-in request, and wiped. Only the token the server answers with is kept,
   in Windows Credential Manager (NK_ACH_EVENT_LOGIN_SUCCEEDED below). */
static bool player_achievements_submit_sign_in(PlayerRun *run) {
    if (!run) return false;
    char username[PLAYER_UI_RA_USERNAME_MAX + 1u];
    char password[PLAYER_UI_RA_PASSWORD_MAX + 1u];
    /* Taken first, so the form's password is gone whatever happens next. */
    const bool taken = player_ui_nk_take_sign_in(run->next_ui, username, sizeof username,
                                                 password, sizeof password);
    bool started = false;
    if (!taken) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Enter your username and password.");
    } else if (run->app.achievements_preview) {
        /* --view=achievements-sign-in: a picture of the form, with the switch off. */
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "This sign-in page is a preview; turn RetroAchievements on to sign in.");
    } else if (!run->app.settings.achievements_enabled ||
               !run->app.achievements_store_available) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "%s", nk_platform_host_kind() == NK_HOST_WINDOWS
                     ? "Turn RetroAchievements on first. Sign-in also needs Windows Credential Manager."
                     : player_achievements_unavailable());
    } else if (run->achievements_login_pending) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Sign-in is already in progress.");
    } else if (!player_achievements_create(run)) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "RetroAchievements could not initialize.");
    } else if (!nk_ach_begin_login_with_password(run->achievements, username, password)) {
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status,
                 "Sign-in could not start.");
    } else {
        started = true;
    }
    nk_secure_zero(password, sizeof password);
    nk_secure_zero(username, sizeof username);
    if (!started) return false;
    run->achievements_login_pending = true;
    run->achievements_login_from_form = true;
    run->achievements_login_abandoned = false;
    run->achievements_signout_pending = false;
    run->app.achievements_sign_in_abandoned = false;
    snprintf(run->app.achievements_status, sizeof run->app.achievements_status, "Signing in.");
    return true;
}

/* The frame service's thread (nk_platform_guest_memory_channel_serve): one evaluation for each
   VBLANK the runtime publishes, while the guest is paused on that VBLANK, and the runtime goes
   on as soon as it returns. It never waits for this player's event loop, which a modal box or
   a dragged window stops: it enters nothing but the bridge, whose lock it takes. */
static void player_ach_serve_frame(void *context) {
    PlayerRun *run = (PlayerRun *)context;
    nk_ach_frame(run->achievements);
}

static void player_achievements_stop_channel(PlayerRun *run) {
    if (!run) return;
    if (run->guest_memory_channel.view) {
        /* Stops the frame service, waits for it, then unmaps the arena it read. Nothing here
           holds the bridge's lock, which a frame in progress needs to finish. */
        nk_platform_guest_memory_channel_stop(&run->guest_memory_channel);
        nk_platform_guest_memory_channel_close(&run->guest_memory_channel);
    }
    if (run->achievements) {
        nk_ach_set_memory(run->achievements, NULL);
        /* The game has ended: rc_client sends no more Rich Presence pings for it. */
        nk_ach_unload_game(run->achievements);
    }
    run->guest_memory_channel_active = false;
    run->achievements_game_hash[0] = '\0';
}

/* Ends the frame service but keeps the arena mapped. The runtime may not have opened the channel
   yet, and a section already gone then would end the game's start
   (GUEST_MEMORY_CHANNEL_UNAVAILABLE). Its next VBLANK sees the stop and turns its hook off; the
   mapping is closed by player_achievements_stop_channel once the game has exited, at the next
   launch or at shutdown, which also waits for the service thread. */
static void player_achievements_end_frames(PlayerRun *run) {
    if (!run || !run->guest_memory_channel_active) return;
    nk_platform_guest_memory_channel_stop(&run->guest_memory_channel);
    if (run->achievements) {
        nk_ach_set_memory(run->achievements, NULL);
        /* No frame is evaluated any more, so no ping says the game is being played. */
        nk_ach_unload_game(run->achievements);
    }
    run->guest_memory_channel_active = false;
    run->achievements_game_hash[0] = '\0';
}

/* Audit F-1eacbfb4: while a game runs or is starting, its runtime may not have opened the channel
   yet, and closing the section now would end the game's start (GUEST_MEMORY_CHANNEL_UNAVAILABLE).
   Then only the frames end, and player_frame_game_session closes the mapping once the game has
   exited. With no game, the channel closes now. */
static void player_achievements_release_channel(PlayerRun *run) {
    if (!run) return;
    if (run->app.is_game_running || run->app.launch_pending) {
        player_achievements_end_frames(run);
    } else {
        player_achievements_stop_channel(run);
    }
}

static void player_achievements_shutdown(PlayerRun *run) {
    if (!run) return;
    run->achievements_shutting_down = true;
    player_achievements_sync_transport(run);
    /* After this the bridge is entered from this thread alone. */
    player_achievements_stop_channel(run);
    PlayerAchHttpJob *job = run->ach_http_job;
    if (job) {
        if (job->thread) {
            /* The request on its way ends now instead of at WinHTTP's timeouts. It is answered
               as a retry, or refused when it had not started, and the unlock it carried stays
               in the queue saved below, for the next run. */
            package_http_cancel(run->ach_http_cancel);
            SDL_WaitThread(job->thread, NULL);
            job->thread = NULL;
        }
        SDL_SetAtomicInt(&job->done, 1);
        player_ach_http_poll(run);
    }
    if (run->achievements) {
        if (player_achievements_queue_saves_allowed(run) && !player_achievements_save_queue(run))
            fprintf(stderr, "[PLAYER] RetroAchievements: unlock-queue.bin could not be saved at "
                            "shutdown; unlocks not yet sent are lost\n");
        nk_ach_destroy(run->achievements);
        run->achievements = NULL;
    }
    player_achievements_forget_badges(run);
    if (run->achievements_lock) {
        SDL_DestroyMutex(run->achievements_lock);
        run->achievements_lock = NULL;
    }
    if (run->ach_badge_cache_lock) {
        SDL_DestroyMutex(run->ach_badge_cache_lock);
        run->ach_badge_cache_lock = NULL;
    }
    /* No request uses it: the job above has ended, and the transport is closed. */
    package_http_cancel_destroy(run->ach_http_cancel);
    run->ach_http_cancel = NULL;
}

static void player_achievements_prepare_launch(PlayerRun *run, PlayerLaunchWork *work) {
    if (!run || !work) return;
    work->guest_memory_channel[0] = '\0';
    player_achievements_clear_list(run);
    player_app_set_achievements_start_status(&run->app, NULL);
    snprintf(run->achievements_disc_id, sizeof run->achievements_disc_id, "%s",
             work->game.disc_id);
    if (run->guest_memory_channel_active || run->guest_memory_channel.view) {
        player_achievements_stop_channel(run);
    }
    if (!run->app.settings.achievements_enabled || !run->app.achievements_signed_in ||
        !run->app.achievements_store_available || !run->achievements ||
        (player_ui_test_active(&run->ui_test) && !player_ui_test_achievements_from_files())) return;
    /* An unlock is earned only in the game as released, read where a PSP has it: with cheats, the
       60 FPS game-logic package or a game loaded elsewhere this launch identifies no disc, asks for
       no set, evaluates no frame and sends nothing, and the status line says why. */
    const char *blocked = player_launch_achievements_block(work);
    if (blocked) {
        player_app_set_achievements_start_status(&run->app, blocked);
        fprintf(stderr, "[PLAYER] RetroAchievements is off for this game: %s\n", blocked);
        return;
    }

    char hash[33] = "";
    if (!work->game.iso_path[0] || !nk_ach_psp_hash_iso(work->game.iso_path, hash)) {
        player_app_set_achievements_start_status(
            &run->app, "RetroAchievements game identification needs a readable ISO containing "
                       "PARAM.SFO and EBOOT.BIN.");
        return;
    }
    char channel_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    static uint32_t sequence;
    const uint64_t nonce = SDL_GetTicksNS() ^ ((uint64_t)++sequence << 32);
    const int written = snprintf(channel_name, sizeof channel_name,
                                 "Local\\NakagawaRecomp.GuestMemory.%u.%016llx",
                                 (unsigned)nk_platform_process_id(),
                                 (unsigned long long)nonce);
    if (written <= 0 || (size_t)written >= sizeof channel_name ||
        !nk_platform_guest_memory_channel_create(&run->guest_memory_channel, channel_name,
                                                  player_launch_guest_arena_size(work))) {
        player_app_set_achievements_start_status(
            &run->app, "The local guest-memory channel is unavailable; achievements are off for this run.");
        return;
    }
    /* Every region of rcheevos' PSP map (kernel, user and extended RAM), which the arena holds
       at its guest addresses. */
    NkAchMemory memory = {
        run->guest_memory_channel.arena + NK_ACH_PSP_MAP_GUEST_START,
        NK_ACH_PSP_MAP_GUEST_START,
        (uint32_t)run->guest_memory_channel.arena_size - NK_ACH_PSP_MAP_GUEST_START,
    };
    nk_ach_set_memory(run->achievements, &memory);
    if (!nk_ach_begin_load_game(run->achievements, hash)) {
        player_achievements_stop_channel(run);
        player_app_set_achievements_start_status(
            &run->app, "RetroAchievements refused the game hash; achievements are off for this run.");
        return;
    }
    snprintf(work->guest_memory_channel, sizeof work->guest_memory_channel, "%s", channel_name);
    snprintf(run->achievements_game_hash, sizeof run->achievements_game_hash, "%s", hash);
    run->guest_memory_channel_active = true;
    run->guest_memory_channel_checked = false;
    if (!nk_platform_guest_memory_channel_serve(&run->guest_memory_channel,
                                                player_ach_serve_frame, run)) {
        player_achievements_stop_channel(run);
        work->guest_memory_channel[0] = '\0';
        player_app_set_achievements_start_status(
            &run->app, "The local guest-memory service could not start; achievements are off for this run.");
        return;
    }
    player_app_set_achievements_start_status(&run->app, "Loading the game's achievement set.");
}

static void player_achievements_sign_out(PlayerRun *run) {
    if (!run) return;
    bool removed = player_ach_credential_delete();
    player_achievements_release_channel(run);
    player_achievements_clear_list(run);
    run->app.achievements_signed_in = false;
    run->app.achievements_account[0] = '\0';
    if (run->achievements_login_pending) {
        /* The sign-in still on its way ends, and its records go, when it answers. */
        run->achievements_signout_pending = true;
        snprintf(run->app.achievements_status, sizeof run->app.achievements_status, "%s",
                 removed ? "Signed out."
                         : "Sign-out could not remove the token from Credential Manager.");
    } else {
        player_achievements_end_account(run, removed);
    }
}

/* What the store holds beside the key in use, by reading it. */
typedef enum {
    STEAM_ART_STORE_NO_KEY = 0,
    STEAM_ART_STORE_THIS_KEY,
    STEAM_ART_STORE_OTHER_KEY
} SteamArtStored;

static SteamArtStored player_steam_art_stored(const PlayerRun *run) {
    char key[NK_STEAM_ART_KEY_MAX + 1u];
    SteamArtStored stored = STEAM_ART_STORE_NO_KEY;
    if (!player_steam_art_store_available()) return stored;
    memset(key, 0, sizeof(key));
    if (player_steam_art_credential_read(key, sizeof(key))) {
        stored = strcmp(key, run->steam_art_key) == 0 ? STEAM_ART_STORE_THIS_KEY
                                                      : STEAM_ART_STORE_OTHER_KEY;
    }
    nk_secure_zero(key, sizeof(key));
    return stored;
}

/* What the pages may know of the key: its length and where it is kept. Kept is said only of a
   key the store gives back. A key typed before Turn on is not saved, and nothing is said of it. */
static void player_steam_art_key_changed(PlayerRun *run, const char *note) {
    run->app.steam_art_key_chars = strlen(run->steam_art_key);
    if (!note && run->app.steam_art_key_chars > 0u) {
        if (!player_steam_art_store_available()) {
            note = NK_UI_STR(SETTINGS_STEAM_ART_KEY_SESSION);
        } else {
            const SteamArtStored stored = player_steam_art_stored(run);
            if (stored == STEAM_ART_STORE_THIS_KEY) {
                note = NK_UI_STR(SETTINGS_STEAM_ART_KEY_STORED);
            } else if (stored == STEAM_ART_STORE_OTHER_KEY || run->app.settings.steam_artwork) {
                note = NK_UI_STR(SETTINGS_STEAM_ART_KEY_NOT_STORED);
            }
        }
    }
    run->app.steam_art_key_note = note;
}

/* The key the store holds: read at start while the switch is on, else when its page opens. */
static void player_steam_art_load_key(PlayerRun *run) {
    if (run->steam_art_key[0] == '\0' && player_steam_art_store_available() &&
        (!player_steam_art_credential_read(run->steam_art_key, sizeof(run->steam_art_key)) ||
         !nk_steam_art_key_ok(run->steam_art_key))) {
        nk_secure_zero(run->steam_art_key, sizeof(run->steam_art_key));
    }
    player_steam_art_key_changed(run, NULL);
}

/* Wipes the key here and in the store. False when the store kept it. */
static bool player_steam_art_forget_key(PlayerRun *run) {
    char key[NK_STEAM_ART_KEY_MAX + 1u];
    bool kept = false;
    nk_secure_zero(run->steam_art_key, sizeof(run->steam_art_key));
    if (player_steam_art_store_available() &&
        !player_steam_art_credential_delete()) {
        /* Nothing to delete fails too; only a key still there is a failure. */
        kept = player_steam_art_credential_read(key, sizeof(key));
        nk_secure_zero(key, sizeof(key));
    }
    player_steam_art_key_changed(run, kept ? NK_UI_STR(SETTINGS_STEAM_ART_KEY_NOT_REMOVED) : NULL);
    return !kept;
}

/* The key goes to the store once the switch is on: before that it is the page's. With the switch
   off again it still takes the place of a key the store holds, or the old one would be back at
   the next start. player_steam_art_key_changed reads what came of it. */
static void player_steam_art_store_key(PlayerRun *run) {
    if (run->steam_art_key[0] && player_steam_art_store_available() &&
        (run->app.settings.steam_artwork ||
         player_steam_art_stored(run) == STEAM_ART_STORE_OTHER_KEY)) {
        (void)player_steam_art_credential_write(run->steam_art_key);
    }
    player_steam_art_key_changed(run, NULL);
}

static void player_steam_art_settings_action(PlayerRun *run, PlayerUiSettingsOp op) {
    char key[NK_STEAM_ART_KEY_MAX + 1u];
    if (!run) return;
    switch (op) {
    case PLAYER_UI_SETTINGS_OPEN_STEAM_ART:
        player_steam_art_load_key(run);
        player_app_show_steam_art_settings(&run->app, true);
        break;
    case PLAYER_UI_SETTINGS_TAKE_STEAM_ART_KEY:
        if (player_ui_nk_take_steam_art_key(run->next_ui, key, sizeof(key)) &&
            nk_steam_art_key_ok(key)) {
            memcpy(run->steam_art_key, key, sizeof(key));
            player_steam_art_store_key(run);
        }
        nk_secure_zero(key, sizeof(key));
        break;
    case PLAYER_UI_SETTINGS_STEAM_ART_TURN_ON:
        if (player_app_set_steam_artwork(&run->app, true)) player_steam_art_store_key(run);
        break;
    case PLAYER_UI_SETTINGS_STEAM_ART_TURN_OFF:
        (void)player_app_set_steam_artwork(&run->app, false);
        break;
    case PLAYER_UI_SETTINGS_STEAM_ART_REMOVE_KEY:
        run->app.steam_art.cancel = run->app.steam_art.busy != NK_STEAM_ART_WORK_NONE;
        (void)player_steam_art_forget_key(run);
        break;
    default: break;
    }
}

static void player_achievements_settings_action(PlayerRun *run, PlayerUiSettingsOp op) {
    if (!run) return;
    PlayerApp *app = &run->app;
    /* The consent card and the sign-in form connect nothing and read no credential: they open
       and close as in any run. */
    if (op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_NOT_NOW) {
        player_app_achievements_card_not_now(app);
        return;
    }
    if (op == PLAYER_UI_SETTINGS_SIGN_IN_ACHIEVEMENTS) {
        (void)player_app_open_achievements_sign_in(app);
        return;
    }
    if (op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_IN_CANCEL) {
        player_app_close_achievements_sign_in(app);
        return;
    }
    if (op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_STAY) {
        player_app_close_achievements_sign_out(app);
        return;
    }
    if (op == PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS && !app->settings.achievements_enabled) {
        /* Off: the consent card, the only way it turns on. Nothing is created or sent. */
        (void)player_app_open_achievements_card(app);
        return;
    }
    if (player_ui_test_active(&run->ui_test) && !player_ui_test_achievements_from_files()) {
        /* A native UI regression run stays offline and reads no credential: the card's AGREE,
           SIGN IN, the switch's Off and Sign out are refused, and say so. The form's password
           is wiped all the same. A run that names NK_UI_TEST_ACH_DIR (#4760) lets them work:
           fixtures answer its requests and its token stays in memory. */
        if (op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT) {
            char username[PLAYER_UI_RA_USERNAME_MAX + 1u];
            char password[PLAYER_UI_RA_PASSWORD_MAX + 1u];
            (void)player_ui_nk_take_sign_in(run->next_ui, username, sizeof username, password,
                                            sizeof password);
            nk_secure_zero(password, sizeof password);
            nk_secure_zero(username, sizeof username);
        }
        snprintf(app->achievements_status, sizeof app->achievements_status,
                 "RetroAchievements is not available in a UI regression run.");
        return;
    }
    /* Answered: whatever comes of it is said on the page under the question. */
    if (op == PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_OUT_CONFIRM)
        player_app_close_achievements_sign_out(app);
    if (app->launch_pending) {
        player_app_set_achievements_start_status(
            app, "Wait for the current launch before changing RetroAchievements.");
        return;
    }
    /* What the press answers is newer than what the running game's start said. */
    player_app_set_achievements_start_status(app, NULL);
    switch (op) {
    case PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS:
        if (app->settings.achievements_enabled) {
            player_app_set_achievements_enabled(app, false);
            player_achievements_sync_transport(run);
            /* Nothing more is sent: the bridge answers what waits itself (nk_ach_set_online). */
            if (run->achievements) nk_ach_set_online(run->achievements, false);
            if (run->achievements_signout_pending) {
                /* The Sign out that waited for the sign-in's answer ends the account now. When
                   the token is gone, nk_ach_sign_out replaced rc_client and the answer is
                   dropped, so no sign-in is pending any more; when it is still stored, the
                   records stay and the aborted sign-in answers as LOGIN_FAILED. */
                run->achievements_signout_pending = false;
                const bool removed = player_ach_credential_delete();
                player_achievements_end_account(run, removed);
                if (removed) run->achievements_login_pending = false;
            } else if (run->achievements) {
                nk_ach_logout(run->achievements);
            }
            player_achievements_release_channel(run);
            player_achievements_clear_list(run);
            app->achievements_signed_in = false;
            app->achievements_account[0] = '\0';
            snprintf(app->achievements_status, sizeof app->achievements_status,
                     "RetroAchievements is off.");
            return;
        }
        break;
    case PLAYER_UI_SETTINGS_ACHIEVEMENTS_AGREE:
        /* The card's AGREE AND TURN ON: the switch turns on, then the client starts. With a
           stored token it signs in by itself; without one the sign-in form opens. */
        if (!player_app_achievements_card_agree(app)) return;
        player_achievements_start(run);
        if (!run->achievements_login_pending && !app->achievements_signed_in)
            (void)player_app_open_achievements_sign_in(app);
        break;
    case PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT:
        (void)player_achievements_submit_sign_in(run);
        break;
    case PLAYER_UI_SETTINGS_SIGN_OUT_ACHIEVEMENTS:
        /* Unlocks not sent yet go with the account, so it asks first (#5595). */
        if (!player_app_ask_achievements_sign_out(app, player_run_unsent_unlocks(run)))
            player_achievements_sign_out(run);
        break;
    case PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_OUT_CONFIRM:
        player_achievements_sign_out(run);
        break;
    default:
        break;
    }
}

/* Go offline (#4959) as this launcher last saw it; it may have been changed in another one. On:
   nothing new starts (nk_offline) and what is on its way ends now. Off: each feature goes on by the
   player's own choices, with no click repeated. */
static void player_follow_go_offline(PlayerRun *run) {
    PlayerApp *app = &run->app;
    const bool on = nk_offline();
    if (on == run->offline_seen) return;
    run->offline_seen = on;
    player_app_go_offline_changed(app);
    player_achievements_sync_transport(run);
    if (!on) {
        player_app_online_check_reset(app);
        if (!run->achievements) {
            /* It started offline. A UI regression run signs in only from its own files. */
            if (player_ui_test_active(&run->ui_test) ? player_ui_test_achievements_from_files()
                                                     : run->interactive_window) {
                player_achievements_start(run);
            }
        } else if (app->settings.achievements_enabled) {
            nk_ach_set_online(run->achievements, true);
            if (!app->achievements_signed_in && !run->achievements_login_pending)
                player_achievements_sign_in_stored(run);
        }
        return;
    }
    package_http_end_all();
    app->request_cover_art_refresh = false;
    if (app->cover_art_refresh.active && app->active_view == VIEW_BUILD_CACHE)
        snprintf(app->settings_result, sizeof(app->settings_result), "%s", NK_UI_STR(SHARED_OFFLINE_REASON));
    app->cover_art_refresh.active = false;
    player_cover_art_stop(app, &run->cover_art);
    player_online_check_shutdown();
    app->online_check.running = false;
    player_app_online_check_reset(app);
    if (s_update_job && s_update_job->kind != PLAYER_UPDATE_JOB_INSTALL) {
        s_update_job->went_offline = true;
        player_update_cancel(s_update_job);
    }
    if (app->news_state == NK_NEWS_LOADING) player_news_clear(app);
    if (s_cheat_db_job && s_cheat_db_job->kind != PLAYER_CHEAT_DB_IMPORT)
        player_cheat_db_cancel_job(s_cheat_db_job);
    player_counts_stop();
    if (app->prerequisite_job_started || app->prerequisite_fetcher_started)
        player_app_prereq_cancel(app);
    /* A game's set stays loaded: its unlocks wait in the queue and are sent once online again. */
    if (run->achievements) nk_ach_set_online(run->achievements, false);
}

/* A Linux or macOS install uses its earlier folders while the new one exists too (#324,
   nk_data_migrate.h): the library and the log name both. Nothing is moved, and the start goes on. */
static void player_note_data_layout(PlayerApp *app) {
    static NkUserDataLayout layout;
    if (nk_platform_user_data_layout(&layout) &&
        nk_data_layout_notice(&layout, app->data_folder_notice, sizeof(app->data_folder_notice))) {
        fprintf(stderr, "[PLAYER] %s\n", app->data_folder_notice);
    }
}

static void player_run_init(PlayerRun *run) {
    player_app_init_data(&run->app);
    /* Here, because a shortcut starts its game without opening the window. */
    SDL_Locale **locales = SDL_GetPreferredLocales(NULL);
    if (locales && locales[0])
        run->app.settings.device_language = player_device_language(locales[0]->language, locales[0]->country);
    SDL_free(locales);
    run->app.vulkan_missing =
        player_vulkan_missing(nk_platform_host_kind(), getenv("NK_ANDROID_VULKAN_1_1"));
    run->app.news_available = player_ui_test_news_transport() != NULL ||
                              package_builder_native_transport() != NULL;
    run->app.cover_art_available = !player_ui_test_cover_art_no_transport() &&
                                   (player_ui_test_cover_art_transport() != NULL ||
                                    package_builder_native_transport() != NULL);
    snprintf(run->app.player_version, sizeof(run->app.player_version), "%s", NK_PLAYER_VERSION);
    player_note_data_layout(&run->app);
    const char *executable_directory = SDL_GetBasePath();
    if (executable_directory) {
        player_app_discover_showcase(&run->app, executable_directory);
    }
    /* The transports the fetch would use (nk_adhoc_list_fetch). A build with neither uses the
       shipped list, and the card and the picker say so (#4954). */
    run->app.online_play_list_downloadable =
        !player_ui_test_adhoc_list_no_transport() &&
        nk_adhoc_list_downloadable(player_ui_test_adhoc_list_transport());
    run->app.update_check_available = !(PLAYER_UI_TEST_BUILD && getenv("NK_UI_TEST_NO_UPDATE_CHECK")) &&
                                      !player_ui_test_adhoc_list_no_transport() &&
                                      nk_update_check_available(player_ui_test_update_transport());
}

/* Reads the normalized command line (player_cli_normalize), then checks it. */
static int player_parse_command_line(PlayerRun *run, int argc, char *argv[]) {
    PlayerApp *app = &run->app;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--experimental-60hz") == 0) {
            player_app_set_experimental_60hz_session(app, true);
        } else if (strcmp(argv[i], "--cheats") == 0) {
            /* Cheats on for this session (#2639), from each game's own file. A file named by
               --cheats-file, before or after, stays the one read. */
            if (!app->cheats_session) (void)player_app_set_cheats_session(app, NULL);
        } else if (strncmp(argv[i], "--cheats-file=", 14) == 0) {
            if (!argv[i][14] || !player_app_set_cheats_session(app, argv[i] + 14)) {
                fprintf(stderr, "[PLAYER] --cheats-file must name a cheat file that exists.\n");
                return 2;
            }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        } else if (player_ui_test_parse_arg(&run->ui_test, argv[i])) {
            /* A --ui-test-* option, taken by the harness. */
#endif
        } else if (strncmp(argv[i], "--screenshot=", 13) == 0) {
            run->screenshot_path = argv[i] + 13;
        } else if (strncmp(argv[i], "--view=", 7) == 0) {
            run->test_view = argv[i] + 7;
        } else if (strncmp(argv[i], "--manifest-overlay=", 19) == 0) {
            run->manifest_overlay_path = argv[i] + 19;
        } else if (strncmp(argv[i], "--iso=", 6) == 0 || strncmp(argv[i], "--game=", 7) == 0) {
            /* --game is --iso's other name (a launcher's {input:game} template). */
            const char *path = argv[i] + (argv[i][2] == 'i' ? 6 : 7);
            if (run->initial_iso_path && strcmp(run->initial_iso_path, path) != 0) {
                fprintf(stderr, "[PLAYER] Give one disc image: --iso and --game name "
                                "different files.\n");
                return 2;
            }
            run->initial_iso_path = path;
        } else if (strcmp(argv[i], "--prepare") == 0) {
            run->stage_initial_iso = true;
            run->stage_only = true;
            run->prepare = true;
            s_player_prepare_active = true;
        } else if (strncmp(argv[i], "--expect-disc=", 14) == 0) {
            run->expect_disc = argv[i] + 14;
        } else if (strncmp(argv[i], "--user-data-root=", 17) == 0) {
            /* Applied by player_apply_user_data_root before the library loaded. A Steam
               shortcut made here passes the same folder on (#2152). */
            if (!nk_platform_absolute_path(argv[i] + 17, app->user_data_root,
                                           sizeof(app->user_data_root))) {
                app->user_data_root[0] = '\0';
            }
        } else if (strncmp(argv[i], "--runtime-root=", 15) == 0) {
            run->runtime_root_path = argv[i] + 15;
        } else if (strncmp(argv[i], "--runtime-bin=", 14) == 0) {
            /* Keep the old spelling as a compatibility alias. The value is a
               resolver root, not necessarily a binary path. */
            run->runtime_root_path = argv[i] + 14;
        } else if (strcmp(argv[i], "--launch-now") == 0) {
            run->launch_now = true;
        } else if (strcmp(argv[i], "--stage") == 0) {
            run->stage_initial_iso = true;
        } else if (strcmp(argv[i], "--stage-only") == 0) {
            run->stage_initial_iso = true;
            run->stage_only = true;
        } else if (strncmp(argv[i], "--launch-index=", 15) == 0) {
            run->launch_index_requested = true;
            if (!player_parse_index(argv[i] + 15, &run->launch_index)) {
                fprintf(stderr, "[PLAYER] --launch-index must be a whole number from 0 up, "
                                "the game's place in the library.\n");
                return 2;
            }
        } else if (strncmp(argv[i], PLAYER_LAUNCH_TITLE_ARG,
                           sizeof(PLAYER_LAUNCH_TITLE_ARG) - 1u) == 0) {
            run->launch_title = argv[i] + sizeof(PLAYER_LAUNCH_TITLE_ARG) - 1u;
        } else if (strncmp(argv[i], "--width=", 8) == 0 ||
                   strncmp(argv[i], "--height=", 9) == 0) {
            bool width = argv[i][2] == 'w';
            uint32_t value = 0u;
            if (!player_parse_positive_u32(argv[i] + (width ? 8 : 9),
                                           PLAYER_MAX_OVERRIDE_DIMENSION, &value)) {
                fprintf(stderr, "[PLAYER] --width and --height must be whole numbers from 1 "
                                "to %u.\n", PLAYER_MAX_OVERRIDE_DIMENSION);
                return 2;
            }
            if (width) run->override_w = (int)value;
            else run->override_h = (int)value;
        } else if (strncmp(argv[i], "--render-scale=", 15) == 0) {
            char *end = NULL;
            float value = strtof(argv[i] + 15, &end);
            if (end == argv[i] + 15 || *end != '\0' ||
                !(value >= PLAYER_UI_MIN_SCALE && value <= PLAYER_UI_MAX_SCALE)) {
                fprintf(stderr, "[PLAYER] --render-scale must be a number from 0.25 to 8.\n");
                return 2;
            }
            run->capture_render_scale = value;
        } else if (strcmp(argv[i], "--demo") == 0) {
            run->populate_sample = true;
        } else if (strcmp(argv[i], "--headless-launch") == 0) {
            app->launch_headless = true;
        } else if (strncmp(argv[i], "--headless-accept-presented-frames=", 35) == 0) {
            if (!player_parse_positive_u32(
                    argv[i] + 35, NK_HEADLESS_ACCEPTANCE_MAX_PRESENTED_FRAMES,
                    &app->headless_accept_presented_frames)) {
                fprintf(stderr,
                        "[PLAYER] Invalid --headless-accept-presented-frames value.\n");
                return 2;
            }
        } else if (strncmp(argv[i], "--headless-timeout-ms=", 22) == 0) {
            if (!player_parse_positive_u32(argv[i] + 22,
                                           NK_HEADLESS_ACCEPTANCE_MAX_TIMEOUT_MS,
                                           &app->headless_launch_timeout_ms)) {
                fprintf(stderr, "[PLAYER] Invalid --headless-timeout-ms value.\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--empty") == 0) {
            run->force_empty = true;
        } else if (strcmp(argv[i], "--wizard") == 0) {
            run->force_empty = true;
            run->test_view = "wizard";
        } else if (strncmp(argv[i], "--ui=", 5) == 0) {
            /* The launcher switch is gone with the old renderer, but shortcuts
               installed before then still pass --ui=next: name it, carry on. */
            fprintf(stderr, "[PLAYER] Ignoring %s: that switch was removed, and the nk "
                            "launcher is the only launcher.\n", argv[i]);
        } else {
            /* player_cli_normalize took only names in k_player_cli_options, so an option
               reaching here is in the table but has no handler: a defect, never ignored. */
            fprintf(stderr, "[PLAYER] Internal error: the option %s has no handler.\n", argv[i]);
            return 2;
        }
    }

    if (run->launch_title && run->launch_index_requested) {
        fprintf(stderr, "[PLAYER] Use --launch-title or --launch-index, not both.\n");
        return 2;
    }
    if (run->expect_disc && !run->prepare) {
        fprintf(stderr, "[PLAYER] --expect-disc is read only with --prepare.\n");
        return 2;
    }
    if (run->prepare && (run->launch_now || run->launch_title || run->launch_index_requested ||
                         app->launch_headless)) {
        fprintf(stderr, "[PLAYER] --prepare sets a game up and exits: start it with a second "
                        "run (--launch-title=<disc ID>).\n");
        return 2;
    }
    if ((app->headless_accept_presented_frames > 0u &&
         (!app->launch_headless ||
          (!run->launch_index_requested && !run->launch_now && !run->launch_title))) ||
        (app->headless_launch_timeout_ms > 0u &&
         app->headless_accept_presented_frames == 0u)) {
        fprintf(stderr,
                "[PLAYER] Headless acceptance requires --headless-launch and a launch route; "
                "--headless-timeout-ms requires an acceptance frame count.\n");
        return 2;
    }

    player_ui_test_check_environment(&run->ui_test);
    return PLAYER_RUN_CONTINUE;
}

/* One launcher per data folder (#2006): a second start on the same library and settings
   brings the first launcher's window forward and exits. Screenshots, test views, staging,
   headless launches and UI tests run beside a launcher on purpose and are left alone. */
/* A --launch-title start that cannot go on (#2152). A Steam shortcut started this process,
   which has no console to read: the reason goes to the log and to a message box. Headless
   runs and UI tests only log it, and SR_WINDOW_HIDDEN keeps the box off the desktop. */
static void player_launch_title_refused(const PlayerRun *run, const char *message) {
    fprintf(stderr, "[PLAYER] --launch-title: %s\n", message);
    if (run->app.launch_headless || player_ui_test_active(&run->ui_test)) return;
    player_host_show_simple_message_box(SDL_MESSAGEBOX_ERROR,
                                        "Nakagawa Recomp could not start the game", message,
                                        NULL);
}

/* A windowed --launch-title run whose output could not be kept in the logs folder (#4201).
   Without a console, stderr is that folder's player-output.txt, which may be just as
   unusable, so the warning is also shown in a box, under the same rules as a refusal. */
static void player_launch_title_log_not_kept(const PlayerRun *run) {
    if (run->app.launch_headless || player_ui_test_active(&run->ui_test)) return;
    const char *cache_path = run->app.boot_event_file_path;
    char message[NK_MAX_PATH + 128];
    if (cache_path[0] && nk_platform_file_exists(cache_path)) {
        (void)snprintf(message, sizeof(message),
                       "The game's output could not be saved in the logs folder. It is still "
                       "in %s", cache_path);
    } else {
        (void)snprintf(message, sizeof(message),
                       "The game's output could not be saved in the logs folder, and the run "
                       "left no other copy.");
    }
    player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING,
                                        "Nakagawa Recomp could not keep the game's log", message,
                                        NULL);
}

static int player_claim_single_instance(PlayerRun *run, const PlayerCli *cli) {
    char data_root[NK_MAX_PATH];
    if (run->screenshot_path || run->test_view || run->stage_only || run->app.launch_headless ||
        player_ui_test_active(&run->ui_test)) {
        return PLAYER_RUN_CONTINUE;
    }
    NkInstanceResult result = NK_INSTANCE_UNAVAILABLE;
    if (nk_platform_get_app_data_dir(data_root, sizeof(data_root)))
        result = nk_platform_single_instance_acquire(&run->instance, data_root);
    switch (result) {
    case NK_INSTANCE_ACQUIRED:
        /* No other launcher uses this folder and this one has started nothing yet, so a staging
           folder in it is an interrupted import's (#5414), and one in the inbox an interrupted
           unpack's (#5085). The same holds for the private ZIP of a copy of saves. */
        nk_title_manifest_settle_android_imports(data_root);
        player_app_clear_save_copy();
        nk_title_manifest_clear_android_unpack(nk_platform_android_package_inbox());
        return PLAYER_RUN_CONTINUE;
    case NK_INSTANCE_UNAVAILABLE:
        player_start_refused(cli, NK_UI_STR(SECOND_START_UNAVAILABLE));
        return 2;
    case NK_INSTANCE_RUNNING:
        break;
    }
    if (run->launch_title) {
        /* Started from a Steam shortcut, with no console to read. */
        player_launch_title_refused(run, "Nakagawa Recomp is already open on this data "
                                         "folder, so the game was not started. Start it from "
                                         "the open window, or close that window and start the "
                                         "game again.");
    } else if (run->launch_now || run->launch_index_requested) {
        fprintf(stderr, "[PLAYER] Nakagawa Recomp is already open on this data folder, so the "
                        "game was not started. Start it from the open window.\n");
    } else if (run->initial_iso_path) {
        fprintf(stderr, "[PLAYER] Nakagawa Recomp is already open, so %s was not added. "
                        "Add it from the open window.\n", run->initial_iso_path);
    } else if (run->instance.owner_pid > 0) {
        fprintf(stderr, "[PLAYER] Nakagawa Recomp is already open; showing that window.\n");
    } else {
        fprintf(stderr, "[PLAYER] %s\n", NK_UI_STR(SECOND_START_TITLE));
    }
    bool shown = false;
    if (run->instance.owner_pid > 0) {
        NkProcessHandle first;
        memset(&first, 0, sizeof(first));
        first.process_id = run->instance.owner_pid;
        first.is_active = true;
        shown = nk_platform_bring_process_window_to_front(&first);
        if (!shown) {
            fprintf(stderr, "[PLAYER] The open window could not be brought to the front.\n");
        }
    }
    /* A start from a file association, "Open with" or a shortcut has no console: what it did
       not do is said in a box too, as a --launch-title start's is (#3781). */
    const PlayerSecondStart second = {
        .start_game = run->launch_now || run->launch_index_requested,
        .disc_path = run->initial_iso_path,
        .ignored = cli->ignored,
        .ignored_bare = cli->ignored_bare,
        .window_shown = shown,
    };
    char message[NK_MAX_PATH + 512];
    if (!run->launch_title && player_second_start_message(&second, message, sizeof(message))) {
        player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING, NK_UI_STR(SECOND_START_TITLE),
                                            message, NULL);
    }
    return 0;
}

/* Loads the title manifests, the initial disc image and the demo entries. */
static int player_load_library(PlayerRun *run) {
    PlayerApp *app = &run->app;
    /* A --view= run is an explicit test or capture invocation, so it gets the
       fixture too. --empty wins regardless of argument order. */
    if (run->test_view && strcmp(run->test_view, "empty") != 0) {
        run->populate_sample = true;
    }
    if (run->force_empty) {
        run->populate_sample = false;
    }
    /* --launch-index names a library entry. It does not switch on the demo
       fixtures: an empty library is refused below unless --demo asks for them. */
    if (run->runtime_root_path) {
        player_app_set_runtime_root(app, run->runtime_root_path);
    }
    {
        const char *base = SDL_GetBasePath();
        if (base) player_app_set_install_root(app, base);
    }
    if (run->stage_only && !run->initial_iso_path) {
        fprintf(stderr, run->prepare ? "[PLAYER] --prepare requires --game=<path> (or --iso).\n"
                                     : "[PLAYER] --stage-only requires --iso=<path>.\n");
        return 2;
    }
    if (run->prepare) {
        player_prepare_progress(0.0f, "Reading your disc image");
    }

    /* Title manifests the user keeps in <user data>/manifests are loaded on every
     * start, so a game that needs one is recognized without command-line flags. */
    {
        char user_data_root[NK_MAX_PATH];
        bool have_root = app->runtime_root[0]
            ? snprintf(user_data_root, sizeof(user_data_root), "%s", app->runtime_root) > 0
            : nk_platform_get_app_data_dir(user_data_root, sizeof(user_data_root));
        char manifest_dir[NK_MAX_PATH + 16];
        if (have_root && snprintf(manifest_dir, sizeof(manifest_dir), "%s%cmanifests",
                                  user_data_root, nk_platform_path_separator()) > 0) {
            char report[2048];
            int loaded = nk_title_manifest_load_overlay_dir(manifest_dir, report, sizeof(report));
            if (report[0]) {
                snprintf(app->title_manifest_report,
                         sizeof(app->title_manifest_report), "%s", report);
            }
            if (loaded > 0) printf("[PLAYER] Loaded %d title manifest(s) from %s\n", loaded, manifest_dir);
            if (report[0]) fprintf(stderr, "[PLAYER] Title manifests not loaded:\n%s", report);
        }
    }
    /* An experimental entry saved with no selected executable recovers the
       one its profile binds, without a hand edit of library.json (#1276). */
    for (int i = 0; i < app->game_count; i++) {
        (void)player_app_adopt_profile_executable(app, i);
    }

    /* Load external manifest overlay if requested */
    if (run->manifest_overlay_path) {
        char err_msg[256];
        if (nk_title_manifest_load_overlay(run->manifest_overlay_path, err_msg, sizeof(err_msg))) {
            printf("[PLAYER] External manifest overlay loaded successfully: %s\n", run->manifest_overlay_path);
        } else {
            fprintf(stderr, "[PLAYER] Failed to load external manifest overlay: %s\n", err_msg);
            return 1;
        }
    }

    if (run->initial_iso_path && !run->stage_only && !app->launch_headless &&
        player_app_refuse_missing_file(app, run->initial_iso_path)) {
        fprintf(stderr, "[PLAYER] SOURCE_NOT_FOUND: the file given as --iso is not there.\n");
        run->initial_iso_path = NULL;
        run->populate_sample = false;
    }

    /* In an interactive run, a compressed disc image or a PSN package given as --iso is
       taken once the window is open, exactly as a picked one: read whole for its identity
       and converted on the worker, with the wizard's progress and Cancel, never as a
       wait before the window appears. --stage, --stage-only, --launch-now and
       --headless-launch need the disc image before they go on, so they convert it here,
       with progress on the console. */
    if (run->initial_iso_path && !run->stage_only && !run->stage_initial_iso &&
        !run->launch_now && !app->launch_headless &&
        (player_path_is_pbp_package(run->initial_iso_path) ||
         nk_disc_image_format(run->initial_iso_path) != NK_DISC_FORMAT_NONE)) {
        int n = snprintf(run->deferred_pick_path, sizeof(run->deferred_pick_path), "%s",
                         run->initial_iso_path);
        if (n <= 0 || (size_t)n >= sizeof(run->deferred_pick_path)) {
            fprintf(stderr, "[PLAYER] The path given as --iso is too long.\n");
            return 2;
        }
        run->initial_iso_path = NULL;
        run->populate_sample = false;
    }

    /* A PSN package given as --iso to a command-line route converts once, here, and its
       disc image is then inspected like any --iso (#295 phase 2). */
    if (run->initial_iso_path && player_path_is_pbp_package(run->initial_iso_path)) {
        PlayerPsnPackage package;
        char code[48];
        char message[512];
        bool ok = player_psn_package_inspect(run->initial_iso_path, &package, code, sizeof(code),
                                             message, sizeof(message));
        if (ok && run->expect_disc && !nk_disc_ids_match(package.disc_id, run->expect_disc)) {
            /* A package names its disc before it is converted: refused before anything is
               written, as an .iso is below. */
            fprintf(stderr, "[PLAYER] This package is %s (%s), not %s. Pick your copy of %s, "
                    "then set up again.\n", package.disc_id,
                    package.title[0] ? package.title : "another game", run->expect_disc,
                    run->expect_disc);
            return 2;
        }
        if (ok && !package.iso_ready) {
            int last_percent = -1;
            PlayerPsnConvertCallbacks hooks = { psn_console_progress, NULL, &last_percent };
            printf("[PLAYER] Converting PSN package %s into its disc image...\n",
                   package.disc_id);
            ok = player_psn_package_convert(&package, &hooks, code, sizeof(code), message,
                                            sizeof(message));
        }
        if (!ok && strcmp(code, "HOMEBREW_ALREADY_ADDED") == 0) {
            /* What clears the stop, as the card says it, without the folder the card shows:
               stderr may be player-output.txt, which a problem report collects. */
            char log_line[sizeof(app->last_error.message)];
            player_app_refuse_homebrew_elsewhere(app, &package, log_line, sizeof(log_line));
            fprintf(stderr, "[PLAYER] %s: %s\n", code, log_line);
            if (run->stage_only || app->launch_headless) return 1;
            run->populate_sample = false;
            run->initial_iso_path = NULL;
        } else if (!ok) {
            fprintf(stderr, "[PLAYER] %s: %s\n", code, message);
            if (run->stage_only || app->launch_headless) return 1;
            run->populate_sample = false;
            player_app_set_pick_again_error(app, code, "Package not supported", message,
                                            VIEW_LIBRARY);
            run->initial_iso_path = NULL;
        } else {
            snprintf(run->converted_iso_path, sizeof(run->converted_iso_path), "%s", package.iso_path);
            run->initial_iso_path = run->converted_iso_path;
        }
    }

    /* A compressed disc image given as --iso to a command-line route expands once, here,
       and the expanded .iso is then inspected like any --iso. */
    if (run->initial_iso_path && nk_disc_image_format(run->initial_iso_path) != NK_DISC_FORMAT_NONE) {
        PlayerPsnPackage package;
        char code[48];
        char message[512];
        bool ok = player_disc_image_inspect(run->initial_iso_path, &package, code, sizeof(code),
                                            message, sizeof(message));
        if (ok) {
            int last_percent = -1;
            PlayerPsnConvertCallbacks hooks = { disc_console_progress, NULL, &last_percent };
            printf("[PLAYER] Reading disc image %s, then expanding it unless it was added "
                   "before...\n", nk_disc_format_extension(package.disc_format));
            snprintf(package.library_path, sizeof(package.library_path), "%s",
                     run->app.library.library_path);
            package.expect_disc = run->expect_disc;
            ok = player_disc_image_expand(&package, &hooks, code, sizeof(code), message,
                                          sizeof(message));
            if (ok) {
                printf(package.reused ? "[PLAYER] Disc image %s: using its expanded disc image\n"
                                      : "[PLAYER] Expanded disc image %s into a plain disc image\n",
                       nk_disc_format_extension(package.disc_format));
            }
        }
        if (!ok && strcmp(code, NK_DISC_WRONG_DISC) == 0) {
            /* Known only once expanded; the expansion was removed again (nothing is left). */
            fprintf(stderr, "[PLAYER] %s Pick your copy of %s, then set up again.\n", message,
                    run->expect_disc);
            return 2;
        }
        if (!ok) {
            fprintf(stderr, "[PLAYER] %s: %s\n", code, message);
            if (run->stage_only || app->launch_headless) return 1;
            run->populate_sample = false;
            player_app_set_pick_again_error(app, code, player_disc_refusal_title(code),
                                            message, VIEW_LIBRARY);
            run->initial_iso_path = NULL;
        } else {
            snprintf(run->expanded_iso_path, sizeof(run->expanded_iso_path), "%s", package.iso_path);
            run->initial_source_image = run->initial_iso_path;
            run->initial_iso_path = run->expanded_iso_path;
        }
    }

    /* Inspect initial ISO if requested */
    if (run->initial_iso_path) {
        run->populate_sample = false;
        IsoInspectResult res;
        if (iso_inspect_file(run->initial_iso_path, &res)) {
            printf("[PLAYER] Inspected ISO %s -> Disc ID: %s, Title: %s, Supported: %d\n",
                   run->initial_iso_path, res.disc_id, res.title_name, res.is_supported ? 1 : 0);
            if (run->expect_disc && !nk_disc_ids_match(res.disc_id, run->expect_disc)) {
                /* Before anything is written: the setup step was handed another game. */
                fprintf(stderr, "[PLAYER] This disc image is %s (%s), not %s. Pick your copy of "
                        "%s, then set up again.\n", res.disc_id,
                        res.title_name[0] ? res.title_name : "another game", run->expect_disc,
                        run->expect_disc);
                return 2;
            }
            char profile_error[256] = "";
            if (!player_populate_inspected_game(app, run->initial_iso_path, run->initial_source_image,
                                                &res, profile_error, sizeof(profile_error))) {
                fprintf(stderr, "[PLAYER] Could not create experimental profile: %s\n",
                        profile_error[0] ? profile_error : "unspecified profile error");
                return 4;
            }
            bool demo = player_app_open_showcase_image(app, &app->inspecting_game);
            if (demo && run->stage_only) {
                const GameRecord *game = &app->inspecting_game;
                if (!player_app_game_has_runtime(app, game)) {
                    printf("[PLAYER] STAGING_RESULT status=FAIL disc_id=%s\n", game->disc_id);
                    return 4;
                }
                printf("[PLAYER] STAGED_ROOT %s\n", game->prepared_root);
                printf("[PLAYER] STAGING_RESULT status=PASS disc_id=%s reused=1 runtime=ready\n",
                       game->disc_id);
                return run->prepare ? player_prepare_build(app) : 0;
            }
            const bool interactive = !run->launch_now && !run->stage_only;
            app->defer_program_checks = interactive;
            if (!demo && !interactive && !(res.is_supported && run->stage_initial_iso))
                player_app_build_compatibility_preflight(
                    app, res.success, res.param_sfo_parsed, &res.executables);

            if (run->stage_only && !res.is_supported) {
                /* The inspection above has already written the disc's experimental
                   profile and decrypted its program into the data folder, so say
                   what is there and where the game is added instead. */
                fprintf(stderr, "[PLAYER] Disc %s is not in Nakagawa's title list yet, so "
                        "%s cannot set up its files. Its experimental profile is "
                        "recorded in Nakagawa's data folder and its program was checked there; "
                        "add the disc from the player's library and build it from there.\n",
                        app->inspecting_game.disc_id, run->prepare ? "--prepare" : "--stage-only");
                printf("[PLAYER] STAGING_RESULT status=FAIL disc_id=%s\n",
                       app->inspecting_game.disc_id);
                return 3;
            }

            if (!demo && res.is_supported && run->stage_initial_iso) {
                /* --stage enters the same wizard state used by the file picker,
                   while --stage-only runs the same staging transaction
                   synchronously for the command line and CI. */
                player_app_start_setup_wizard(app);
                app->wizard.iso_selected = true;
                app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
                player_app_build_compatibility_preflight(app, res.success,
                                                          res.param_sfo_parsed,
                                                          &res.executables);
                if (run->stage_only) {
                    if (run->prepare) player_prepare_progress(0.02f, "Setting up the game's files");
                    int staged = player_stage_inspected_title(app);
                    if (staged != 0 || !run->prepare) return staged;
                    return player_prepare_build(app);
                }
                if (app->active_view == VIEW_INSPECTING) app->stage_after_check = true;
                else player_app_wizard_begin_extraction(app);
            } else {
            /* Catalogued titles and structurally identified experimental discs
               are offered on their card. The card's ADD TO LIBRARY stores them,
               as the file picker and the setup wizard already do. --launch-now
               is the one exception: it must launch, a launch needs a library
               record, and the wizard's LAUNCH GAME NOW likewise adds before it
               launches. Images without parsed PARAM.SFO remain refused on the
               unsupported view. */
            bool should_store = res.is_supported || app->inspecting_game.is_experimental;
            bool add_before_launch = should_store && run->launch_now &&
                                     !app->inspecting_game.is_experimental;
            int staging_exit = add_before_launch && !demo ? player_stage_for_launch_now(app) : 0;
            bool stored = add_before_launch && staging_exit == 0 &&
                          (demo || player_app_add_game(app, &app->inspecting_game));

            if (run->launch_now && app->inspecting_game.is_experimental) {
                const char *message =
                    "Launch now is unavailable for experimental games. Starting a game straight "
                    "from its ISO isn't supported yet. This game was not added; review its "
                    "compatibility checks before adding it to the library.";
                fprintf(stderr, "[PLAYER] EXPERIMENTAL_LAUNCH_UNAVAILABLE: %s\n", message);
                /* A headless run has no launcher to show the card in (#4901). */
                if (app->launch_headless) return 3;
                player_app_set_error(app, "EXPERIMENTAL_LAUNCH_UNAVAILABLE",
                                     "Experimental game can't launch yet", message,
                                     "Review compatibility", VIEW_EXPERIMENTAL_TITLE);
            } else if (add_before_launch && staging_exit != 0) {
                /* The staging transaction already explained itself on stderr. */
                if (app->launch_headless) return staging_exit;
                player_app_set_error(app, "GAME_FILES_NOT_READY", "Game files not set up",
                                     app->wizard.extraction_error[0]
                                         ? app->wizard.extraction_error
                                         : "This game's files could not be set up.",
                                     "Back to library", VIEW_LIBRARY);
            } else if (add_before_launch && !stored) {
                fprintf(stderr, "[PLAYER] Could not store %s in the library.\n",
                        app->inspecting_game.disc_id);
                if (app->launch_headless) return 2;
                player_app_set_library_write_error(app);
            } else if (should_store) {
                if (!demo) player_app_set_view(app, app->inspecting_game.is_experimental
                    ? VIEW_EXPERIMENTAL_TITLE : VIEW_SUPPORTED_TITLE);
                if (stored) {
                    printf("[PLAYER] Launching %s now...\n", app->inspecting_game.disc_id);
                    /* nk_library_add_or_update updates an existing record in
                       place rather than appending it, so in a library holding
                       several games the last entry is a DIFFERENT title
                       whenever this disc was already known. Find the entry by
                       its inspected disc ID and file: another image (a fan
                       translation) can have the same disc ID. */
                    int game_idx = player_app_find_added_game(app, &app->inspecting_game);
                    if (game_idx < 0) {
                        fprintf(stderr, "[PLAYER] Disc %s is not in the library after adding it.\n",
                                app->inspecting_game.disc_id);
                        if (app->launch_headless) return 4;
                        player_app_set_added_title_missing_error(app);
                    } else if (app->launch_headless) {
                        /* --launch-now stands in for pressing PLAY NOW: the
                           same launch function and the same bounded wait as
                           --launch-index. */
                        return player_run_command_line_launch(app, game_idx, "--launch-now",
                                                              NULL, NULL);
                    } else if (player_app_add_build_ask_first(app, game_idx)) {
                        /* Its build waits in the inbox: the library asks before it is added. */
                        player_app_set_view(app, VIEW_LIBRARY);
                    } else if (app->update_check_available &&
                               player_app_online_play_consented(&app->settings)) {
                        /* Online play: the event loop starts it, after its version check. */
                        player_app_set_view(app, VIEW_LIBRARY);
                        player_app_request_launch(app, game_idx);
                    } else if (player_app_launch_game(app, game_idx)) {
                        app->launch_time_ms = SDL_GetTicks();
                        /* The disc is in the library now, so the card's
                           ADD TO LIBRARY would be stale: show the library,
                           as the wizard's LAUNCH GAME NOW does. */
                        player_app_set_view(app, VIEW_LIBRARY);
                    } else {
                        fprintf(stderr, "[PLAYER] --launch-now could not start %s: %s\n",
                                app->inspecting_game.disc_id,
                                app->launch_session.last_error[0]
                                    ? app->launch_session.last_error
                                    : app->last_error.message);
                    }
                }
            } else {
                if (run->launch_now && app->launch_headless) {
                    fprintf(stderr, "[PLAYER] --launch-now could not start %s: %s\n",
                            app->inspecting_game.disc_id, NK_UI_STR(DISC_UNSUPPORTED_DETAILS));
                    return 3;
                }
                player_app_set_view(app, VIEW_UNSUPPORTED_TITLE);
            }
            if (!demo && interactive)
                player_app_build_compatibility_preflight(
                    app, res.success, res.param_sfo_parsed, &res.executables);
            }
        } else {
            fprintf(stderr, "[PLAYER] Failed to inspect ISO: %s\n", run->initial_iso_path);
            if (run->stage_only || app->launch_headless) return 1;
            const bool named_boundary = res.boundary_code[0] != '\0';
            const char *message = res.error_message[0]
                ? res.error_message
                : "The selected file isn't a valid disc image.";
            player_app_set_pick_again_error(
                app,
                named_boundary ? res.boundary_code : "ISO_CORRUPT",
                named_boundary ? player_disc_refusal_title(res.boundary_code)
                               : "Not a PSP disc image",
                named_boundary ? message : k_invalid_disc_message, VIEW_LIBRARY);
        }
    }

    /* Entries at or after this index were not loaded from library.json: they are
       the bundled demo samples (or prepared showcase demos) added below. */
    run->user_library_count = app->game_count;
    while (run->user_library_count &&
           player_game_is_showcase(&app->games[run->user_library_count - 1]))
        run->user_library_count--;
    if (run->populate_sample) {
        player_app_populate_sample_games(app);
    }
    player_host_startup("libraryLoaded");
    return PLAYER_RUN_CONTINUE;
}

/* A --view= run's synthetic state: the screen a capture or a test asks for. */
static void player_apply_test_view(PlayerApp *app, const char *test_view) {
    /* Configure test view if requested */
    if (test_view) {
        if (strcmp(test_view, "empty") == 0) {
            app->game_count = 0;
            app->selected_game_index = -1;
            player_app_set_view(app, VIEW_LIBRARY);
        } else if (strcmp(test_view, "library") == 0) {
            player_app_set_view(app, VIEW_LIBRARY);
        } else if (strcmp(test_view, "nickname-prompt") == 0 ||
                   strcmp(test_view, "first-start") == 0) {
            /* Named first-run pages start over the library. */
            player_app_set_view(app, VIEW_LIBRARY);
        } else if (strcmp(test_view, "experimental-library") == 0) {
            /* In-memory synthetic card for rendered UI regression; it is never
               admitted to the user's persistent library. */
            nk_library_init(&app->library);
            app->game_count = 0;
            app->selected_game_index = -1;
            GameRecord experimental;
            memset(&experimental, 0, sizeof(experimental));
            snprintf(experimental.disc_id, sizeof(experimental.disc_id), "TEST00007");
            snprintf(experimental.title_name, sizeof(experimental.title_name),
                     "Nakagawa Synthetic Experimental Fixture");
            snprintf(experimental.title_id, sizeof(experimental.title_id),
                     "synthetic-ui-test-v1");
            experimental.status = NK_STATUS_IDENTIFIED;
            experimental.is_experimental = true;
            app->games[0] = experimental;
            app->game_count = 1;
            app->selected_game_index = 0;
            player_app_set_view(app, VIEW_LIBRARY);
        } else if (strcmp(test_view, "build-preflight-encrypted") == 0 ||
                   strcmp(test_view, "build-preflight-missing-manifest") == 0) {
            /* #1286: an imported title whose current build inputs are refused
               must reach the library title page with BUILD PACKAGE gated. */
            app->game_count = 0;
            app->selected_game_index = -1;
            GameRecord game;
            memset(&game, 0, sizeof(game));
            snprintf(game.disc_id, sizeof(game.disc_id), "TEST00009");
            snprintf(game.title_name, sizeof(game.title_name),
                     "Synthetic Build Preflight Fixture");
            snprintf(game.disc_version, sizeof(game.disc_version), "1.00");
            snprintf(game.title_id, sizeof(game.title_id),
                     "experimental-test00009");
            game.status = NK_STATUS_IDENTIFIED;
            game.is_experimental = true;
            if (strcmp(test_view, "build-preflight-encrypted") == 0) {
                game.executable_eboot_kind = NK_ISO_EXEC_PSP_ENCRYPTED;
                game.executable_selection = NK_ISO_EXEC_SELECTION_NONE;
            } else {
                snprintf(game.selected_executable,
                         sizeof(game.selected_executable), "EBOOT.BIN");
                game.executable_eboot_kind = NK_ISO_EXEC_MIPS_ELF32;
                game.executable_selection = NK_ISO_EXEC_SELECTION_EBOOT;
            }
            app->games[0] = game;
            app->game_count = 1;
            app->selected_game_index = 0;
            PlayerRuntimePackageCacheEntry *package =
                &app->runtime_package_cache[0];
            memset(package, 0, sizeof(*package));
            snprintf(package->disc_id, sizeof(package->disc_id), "%s",
                     game.disc_id);
            snprintf(package->title_id, sizeof(package->title_id), "%s",
                     game.title_id);
            snprintf(package->selected_executable,
                     sizeof(package->selected_executable), "%s",
                     game.selected_executable);
            package->status_valid = true;
            package->status = NK_RUNTIME_PACKAGE_MISSING;
            player_app_set_view(app, VIEW_LIBRARY);
        } else if (strcmp(test_view, "build-ready-experimental") == 0) {
            /* #1276: an experimental entry imported while its EBOOT.BIN was
               encrypted has no selected executable; its build has just bound
               EBOOT.BIN in the profile and passed. In memory only. */
            app->game_count = 0;
            app->selected_game_index = -1;
            GameRecord experimental;
            memset(&experimental, 0, sizeof(experimental));
            snprintf(experimental.disc_id, sizeof(experimental.disc_id), "TEST00009");
            snprintf(experimental.title_name, sizeof(experimental.title_name),
                     "Nakagawa Synthetic Experimental Fixture");
            snprintf(experimental.disc_version, sizeof(experimental.disc_version), "1.00");
            snprintf(experimental.title_id, sizeof(experimental.title_id),
                     "experimental-test00009");
            experimental.status = NK_STATUS_IDENTIFIED;
            experimental.is_experimental = true;
            app->games[0] = experimental;
            app->game_count = 1;
            app->selected_game_index = 0;
            player_app_set_view(app, VIEW_BUILDING_PACKAGE);
            package_builder_init_session(&app->build_session, experimental.disc_id,
                                         experimental.title_name);
            app->build_session.is_complete = true;
        } else if (strcmp(test_view, "ready-library") == 0 ||
                   strcmp(test_view, "ready") == 0 ||
                   strcmp(test_view, "build-ready") == 0) {
            /* Synthetic capture fixture for the post-staging card. It is kept
               in memory only so the screenshot path never writes a fabricated
               title into the user's library. */
            app->game_count = 0;
            app->selected_game_index = -1;
            {
                GameRecord staged;
                memset(&staged, 0, sizeof(staged));
                snprintf(staged.disc_id, sizeof(staged.disc_id), "TEST00006");
                snprintf(staged.title_name, sizeof(staged.title_name),
                         "Nakagawa Display Smoke Fixture");
                snprintf(staged.disc_version, sizeof(staged.disc_version), "1.00");
                snprintf(staged.title_id, sizeof(staged.title_id), "display-smoke-v1");
                snprintf(staged.iso_path, sizeof(staged.iso_path),
                         "tests/fixtures/display_smoke/generate.py");
                snprintf(staged.prepared_root, sizeof(staged.prepared_root),
                         "build/display-smoke-v1/staged");
                staged.status = NK_STATUS_SUPPORTED_PREPARATION;
                staged.assets_staged = true;
                staged.extracted_asset_count = 2361;
                staged.extracted_audio_count = 184;
                staged.extracted_visual_count = 642;
                staged.extracted_layout_count = 97;
                snprintf(staged.last_played, sizeof(staged.last_played), "Never");
                app->games[0] = staged;
                app->game_count = 1;
                app->selected_game_index = 0;
            }
            if (strcmp(test_view, "build-ready") == 0) {
                player_app_set_view(app, VIEW_BUILDING_PACKAGE);
                package_builder_init_session(&app->build_session,
                                             app->games[0].disc_id,
                                             app->games[0].title_name);
                app->build_session.is_complete = true;
            } else {
                player_app_set_view(app, PLAYER_VIEW_READY_LIBRARY);
            }
        } else if (strcmp(test_view, "inspecting") == 0) {
            player_app_set_view(app, VIEW_INSPECTING);
        } else if (strcmp(test_view, "supported") == 0) {
            snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "TEST00001");
            snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name), "Nakagawa Synthetic Allegrex Fixture");
            snprintf(app->inspecting_game.title_id, sizeof(app->inspecting_game.title_id),
                     "synthetic-allegrex-v1");
            player_test_view_preflight(app, false);
            player_app_set_view(app, VIEW_SUPPORTED_TITLE);
        } else if (strcmp(test_view, "experimental") == 0 ||
                   strcmp(test_view, "experimental-blocked") == 0) {
            snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "TEST00007");
            snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name),
                     "Nakagawa Synthetic Experimental Fixture");
            snprintf(app->inspecting_game.title_id, sizeof(app->inspecting_game.title_id),
                     "synthetic-ui-test-v1");
            snprintf(app->inspecting_game.selected_executable,
                     sizeof(app->inspecting_game.selected_executable), "EBOOT.BIN");
            app->inspecting_game.status = NK_STATUS_IDENTIFIED;
            app->inspecting_game.is_experimental = true;
            player_test_view_preflight(app, strcmp(test_view, "experimental-blocked") == 0);
            player_app_set_view(app, VIEW_EXPERIMENTAL_TITLE);
        } else if (strcmp(test_view, "unsupported") == 0) {
            snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "ULES99999");
            snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name), "Unknown PSP game");
            player_app_set_view(app, VIEW_UNSUPPORTED_TITLE);
        } else if (strcmp(test_view, "settings") == 0) {
            player_app_set_view(app, VIEW_SETTINGS);
        } else if (strcmp(test_view, "controller") == 0 || strcmp(test_view, "controller_settings") == 0) {
            player_app_set_view(app, VIEW_CONTROLLER_SETTINGS);
        } else if (strcmp(test_view, "error") == 0) {
            player_app_set_error(app, "SOURCE_NOT_FOUND", "Game file not found",
                                 "Nakagawa could not locate the source ISO file on disk.",
                                 "Locate game ISO", VIEW_LIBRARY);
            app->last_error.pick_again = true;
        } else if (strcmp(test_view, "wizard") == 0 || strcmp(test_view, "wizard1") == 0) {
            player_app_start_setup_wizard(app);
        } else if (strcmp(test_view, "wizard2") == 0) {
            player_app_start_setup_wizard(app);
            app->wizard.step = WIZARD_STEP_SELECT_GAME;
        } else if (strcmp(test_view, "wizard3") == 0) {
            player_app_start_setup_wizard(app);
            snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "UCUS98701");
            snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name), "Hot Shots Tennis: Get a Grip");
            snprintf(app->inspecting_game.disc_version, sizeof(app->inspecting_game.disc_version), "1.00");
            snprintf(app->inspecting_game.iso_path, sizeof(app->inspecting_game.iso_path), "games/tennis.iso");
            app->inspecting_game.status = NK_STATUS_VERIFIED;
            app->wizard.iso_selected = true;
            app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
        } else if (strcmp(test_view, "wizard-staging") == 0) {
            player_app_start_setup_wizard(app);
            snprintf(app->inspecting_game.disc_id, sizeof(app->inspecting_game.disc_id), "TEST00008");
            snprintf(app->inspecting_game.title_name, sizeof(app->inspecting_game.title_name),
                     "Nakagawa Synthetic Staging Fixture");
            snprintf(app->inspecting_game.iso_path, sizeof(app->inspecting_game.iso_path),
                     "tests/fixtures/synthetic_staging.iso");
            app->inspecting_game.status = NK_STATUS_VERIFIED;
            app->wizard.iso_selected = true;
            app->wizard.step = WIZARD_STEP_INSPECT_VERIFY;
            app->wizard.is_extracting = true;
            app->wizard.extraction_percent = 67;
            app->wizard.files_extracted = 7;
            app->wizard.total_files = 12;
            snprintf(app->wizard.extraction_current_file,
                     sizeof(app->wizard.extraction_current_file),
                     "xbdata/menu.xb");
            snprintf(app->wizard.status_message, sizeof(app->wizard.status_message),
                     "Copying the game's files into Nakagawa's data folder…");
        } else if (strcmp(test_view, "online-settings") == 0) {
            player_app_set_view(app, VIEW_ONLINE_SETTINGS);
        } else if (strcmp(test_view, "online-play-settings") == 0) {
            player_online_play_open_page(app);
        } else if (strcmp(test_view, "online-play-card") == 0) {
            player_online_play_open_page(app);
            (void)player_app_open_online_play_card(app, app->settings.online_play_server);
        } else if (strcmp(test_view, "achievements-card") == 0) {
            player_app_set_view(app, VIEW_ONLINE_SETTINGS);
            (void)player_app_open_achievements_card(app);
        } else if (strcmp(test_view, "achievements-sign-in") == 0) {
            /* The form as AGREE leaves it, as a preview: the switch stays off and nothing is
               saved, the client never starts, and SIGN IN is refused (an interactive run
               included); a real AGREE ends the preview. */
            player_app_set_view(app, VIEW_ONLINE_SETTINGS);
            app->achievements_preview = app->achievements_store_available;
            (void)player_app_open_achievements_sign_in(app);
        } else if (strcmp(test_view, "online-play-servers") == 0) {
            player_online_play_open_page(app);
            player_online_play_open_servers(app);
        } else if (strcmp(test_view, "accessibility-settings") == 0) {
            player_app_set_view(app, VIEW_ACCESSIBILITY_SETTINGS);
        } else if (strcmp(test_view, "ace-settings") == 0) {
            player_app_set_view(app, VIEW_ACE_SETTINGS);
        } else if (strcmp(test_view, "build-cache") == 0) {
            player_app_set_view(app, VIEW_BUILD_CACHE);
        } else if (strcmp(test_view, "problem-report") == 0) {
            player_open_problem_report(app);
        } else if (strcmp(test_view, "updates") == 0) {
            player_app_set_view(app, VIEW_UPDATES);
        } else if (strcmp(test_view, "factory-reset") == 0) {
            player_app_open_factory_reset(app);
        } else if (strcmp(test_view, "psp-fonts") == 0) {
            player_app_refresh_font_status(app);
            player_app_set_view(app, VIEW_PSP_FONTS);
        } else if (strcmp(test_view, "developer-log") == 0) {
            app->settings.developer_mode = true;
            player_dev_log_add(app, "test", "synthetic developer log line");
            (void)player_app_open_developer_log(app);
        } else if (strncmp(test_view, "wizard-step-", 12u) == 0) {
            /* A step after the disc check (#6152), with every question open and the library's
               first game building: look, controls, name, updates or play. */
            static const char *const steps[] = {"look", "controls", "name", "updates", "play"};
            player_app_start_setup_wizard(app);
            if (app->game_count > 0) app->inspecting_game = app->games[0];
            app->wizard.extraction_complete = true;
            app->wizard.controls = app->wizard.name = app->wizard.updates = true;
            for (int i = 0; i < 5; ++i)
                if (strcmp(test_view + 12, steps[i]) == 0)
                    app->wizard.step = (WizardStep)(WIZARD_STEP_LOOK + i);
            package_builder_init_session(&app->build_session, app->inspecting_game.disc_id,
                                         app->inspecting_game.title_name);
            app->build_session.is_building = true;
            app->build_session.current_stage = PACKAGE_BUILD_STAGE_COMPILE;
            snprintf(app->build_session.current_stage_name,
                     sizeof(app->build_session.current_stage_name), "compile");
        } else if (strcmp(test_view, "build-failed") == 0) {
            /* A build session that has ended in failure (#1277). */
            player_app_set_view(app, VIEW_BUILDING_PACKAGE);
            package_builder_init_session(&app->build_session, "TEST80001",
                                         "Synthetic Package Fixture");
            app->build_session.is_failed = true;
            app->build_session.current_stage = PACKAGE_BUILD_STAGE_FAILED;
            snprintf(app->build_session.current_stage_name,
                     sizeof(app->build_session.current_stage_name), "compile");
            snprintf(app->build_session.failure_boundary,
                     sizeof(app->build_session.failure_boundary),
                     "Synthetic compile failure.");
        } else if (strcmp(test_view, "building") == 0 || strcmp(test_view, "building_package") == 0 ||
                   strcmp(test_view, "building-parts") == 0) {
            player_app_set_view(app, VIEW_BUILDING_PACKAGE);
            const char *disc = (app->selected_game_index >= 0 && app->selected_game_index < app->game_count)
                ? app->games[app->selected_game_index].disc_id : "TEST80001";
            const char *title = (app->selected_game_index >= 0 && app->selected_game_index < app->game_count)
                ? app->games[app->selected_game_index].title_name : "Synthetic Package Fixture";
            package_builder_init_session(&app->build_session, disc, title);
            app->build_session.is_building = true;
            app->build_session.current_stage = PACKAGE_BUILD_STAGE_COMPILE;
            snprintf(app->build_session.current_stage_name, sizeof(app->build_session.current_stage_name), "compile");
            snprintf(app->build_session.current_message, sizeof(app->build_session.current_message),
                     "Compiling the translated code");
            app->build_session.elapsed_ms = 1420;
            {
                /* The log's lines as nk_cli writes them, through the parser, so the card
                   marks them as it marks a real build's. */
                static const char *const steps[] = {
                    "{\"stage\":\"preflight\",\"status\":\"PASS\","
                    "\"message\":\"The game and its title file are in order\"}",
                    "{\"stage\":\"extract\",\"status\":\"PASS\","
                    "\"message\":\"The game's program files are ready\"}",
                    "{\"stage\":\"compile\",\"status\":\"START\","
                    "\"message\":\"Compiling the translated code\"}",
                };
                for (size_t step = 0; step < sizeof(steps) / sizeof(steps[0]); ++step) {
                    PackageProgressEvent step_event;
                    if (package_builder_parse_progress_line(steps[step], strlen(steps[step]),
                                                            &step_event)) {
                        package_builder_apply_event(&app->build_session, &step_event);
                    }
                }
            }
            if (strcmp(test_view, "building-parts") == 0) {
                /* The compile stage's part count, through the same parser and state
                   machine as a line nk_cli writes. */
                static const char parts_line[] =
                    "{\"stage\":\"compile\",\"status\":\"RUNNING\","
                    "\"message\":\"Compiling part 13 of 40\",\"completed\":12,\"total\":40,"
                    "\"notice\":\"Building uses most of your device's power for a few minutes, "
                    "so other apps may feel slower until it finishes.\"}";
                PackageProgressEvent parts_event;
                if (package_builder_parse_progress_line(parts_line, sizeof(parts_line) - 1u,
                                                        &parts_event)) {
                    package_builder_apply_event(&app->build_session, &parts_event);
                }
            }
        }
    }
}

/* Mechanical launch driver for the real player path (--launch-index, --launch-title). */
static int player_command_line_launch(PlayerRun *run) {
    PlayerApp *app = &run->app;
    const char *route = "--launch-index";
    if (run->launch_title) {
        /* A shortcut names the game, never its place in the list (#2152); it then takes
           the --launch-index route below, package check and all. */
        char message[512];
        int index = -1;
        if (player_app_find_launch_title(app, run->launch_title, &index, message,
                                         sizeof(message)) != PLAYER_LAUNCH_TITLE_FOUND) {
            player_launch_title_refused(run, message);
            return 2;
        }
        run->launch_index_requested = true;
        run->launch_index = index;
        route = "--launch-title";
    }
    /* Mechanical launch driver for the real player path. This deliberately
       stops before SDL initialization: the child runtime owns the game window,
       while the parent waits for its real exit status. A test can set
       SR_BOOT_EVENT_FILE to receive the child's window/first-frame milestones. */
    if (run->launch_index_requested) {
        if (run->user_library_count == 0 && !run->populate_sample) {
            fprintf(stderr, "[PLAYER] --launch-index=%d: your library is empty, so there is "
                    "nothing to launch. Add a game first, or pass --demo to launch the "
                    "bundled SAMPLE demo entries.\n", run->launch_index);
            return 2;
        }
        if (run->launch_index < 0 || run->launch_index >= app->game_count) {
            fprintf(stderr, "[PLAYER] Invalid --launch-index=%d for library count %d.\n",
                    run->launch_index, app->game_count);
            return 2;
        }
        app->selected_game_index = run->launch_index;
        GameRecord launch_game;
        player_app_select_launch_game(app, &app->games[run->launch_index], &launch_game);
        /* Bundled demo entries are not loaded from library.json. */
        bool sample_entry = run->launch_index >= run->user_library_count;
        NkRuntimePackageStatus launch_status =
            player_app_validate_runtime_package(
                app, &launch_game, NULL, NULL, 0);
        /* The launch worker's own rule, under the root it validated the package in. */
        if (!player_runtime_available(launch_status, &launch_game,
                                      player_app_package_root(app, &launch_game))) {
            if (sample_entry) {
                fprintf(stderr, "[PLAYER] Launch index %d is a bundled SAMPLE demo, not in "
                        "library.json, and has no prepared runtime; PLAY NOW is unavailable.\n",
                        run->launch_index);
            } else {
                fprintf(stderr, "[PLAYER] Launch index %d has no prepared runtime; PLAY NOW is unavailable.\n",
                        run->launch_index);
            }
            player_report_acceptance_runtime_unavailable(app);
            if (run->launch_title) {
                char message[320];
                (void)snprintf(message, sizeof(message),
                               "%s is not built for this device yet. Open Nakagawa Recomp and "
                               "build it from its page, then start it from Steam again.",
                               launch_game.title_name[0] ? launch_game.title_name
                                                         : launch_game.disc_id);
                player_launch_title_refused(run, message);
            }
            return 3;
        }
        if (sample_entry) {
            printf("[PLAYER] Launch index %d is a bundled SAMPLE demo, not in library.json: "
                   "PLAY NOW available for %s (%s).\n",
                   run->launch_index, app->games[run->launch_index].disc_id,
                   app->games[run->launch_index].title_name);
        } else {
            printf("[PLAYER] Launch index %d: PLAY NOW available for %s (%s).\n",
                   run->launch_index, app->games[run->launch_index].disc_id,
                   app->games[run->launch_index].title_name);
        }
        bool started = false;
        bool log_not_kept = false;
        int code = player_run_command_line_launch(app, run->launch_index, route, &started,
                                                  &log_not_kept);
        if (run->launch_title && log_not_kept) player_launch_title_log_not_kept(run);
        if (run->launch_title && !started) {
            /* The game did not start: say why where the user looks. Once it started, its
               own exit code is the result, not a launcher failure. */
            char message[NK_MAX_TITLE_LEN + sizeof(app->last_error.message) +
                         sizeof(app->launch_session.last_error) + 32];
            const char *reason = app->launch_session.last_error[0]
                ? app->launch_session.last_error
                : app->last_error.message[0] ? app->last_error.message
                                             : "The game could not be started.";
            (void)snprintf(message, sizeof(message), "%s could not be started. %s",
                           app->games[run->launch_index].title_name, reason);
            player_launch_title_refused(run, message);
        }
        return code;
    }
    return PLAYER_RUN_CONTINUE;
}

/* SDL allows a parentless box even before video starts. Keep the original
   error on stderr too: without a video target the box itself can fail. */
static void player_show_start_failure(const PlayerRun *run, const char *message) {
    if (!run->interactive_window || run->app.launch_headless) return;
    if (run->window) SDL_HideWindow(run->window);
    player_host_show_simple_message_box(SDL_MESSAGEBOX_ERROR,
                                        "Nakagawa Recomp can't start", message, NULL);
}

/* Opens the SDL window and renderer and creates the launcher UI. */
static int player_open_window(PlayerRun *run) {
    PlayerApp *app = &run->app;
    run->interactive_window = run->screenshot_path == NULL && !player_ui_test_active(&run->ui_test);
    nk_title_manifest_set_cancel_check(player_closing, NULL);

    /* Android: the system's Back reaches the launcher only as SDLK_AC_BACK, which goes back
       one view as Esc does (player_back_as_escape) and, on the library, asks as Esc does.
       Untrapped, the system also ended the launcher on every Back, whatever page was open.
       The hint does nothing on other hosts. */
    (void)SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");

    /* Initialize SDL3 */
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        player_show_start_failure(run, NK_UI_STR(ADAPTER_START_SDL_FAILED));
        return 1;
    }
    /* SDL keeps the display awake from video start. The launcher is a menu that can stay open
       for hours, so the display and the PC may sleep as the system says (#3750); a game keeps
       the display awake only while it is played (sdl3vk_set_play_paused). */
    if (!SDL_EnableScreenSaver())
        fprintf(stderr, "The display's sleep setting could not be restored: %s\n", SDL_GetError());

    SDL_DisplayID startup_display = 0;
    memset(&run->usable_bounds, 0, sizeof(run->usable_bounds));
    run->have_usable_bounds = false;
    float display_content_scale = 1.0f;
    run->requested_window = (PlayerWindowRect){
        0, 0, app->window_width, app->window_height
    };
    run->startup_window = run->requested_window;
    PlayerWindowFrame estimated_frame = { 0, 0, 0, 0 };
    int minimum_width = 640;
    int minimum_height = 480;
    if (run->interactive_window) {
        startup_display = player_window_display(&app->settings);
        run->have_usable_bounds = player_display_usable_bounds(startup_display,
                                                          &run->usable_bounds);
        display_content_scale = player_display_content_scale(startup_display);
        run->requested_window = player_requested_window(&app->settings,
                                                    display_content_scale);
        estimated_frame = player_estimated_window_frame(display_content_scale);
        if (run->have_usable_bounds) {
            PlayerWindowRect usable_rect = {
                run->usable_bounds.x, run->usable_bounds.y, run->usable_bounds.w, run->usable_bounds.h
            };
            if (!player_window_fit_to_display(
                    run->requested_window, usable_rect, estimated_frame,
                    app->settings.launcher_window_position_valid,
                    &run->startup_window)) {
                int fallback_width = run->usable_bounds.w -
                    estimated_frame.left - estimated_frame.right;
                int fallback_height = run->usable_bounds.h -
                    estimated_frame.top - estimated_frame.bottom;
                if (fallback_width < 1) fallback_width = 1;
                if (fallback_height < 1) fallback_height = 1;
                run->startup_window = (PlayerWindowRect){
                    run->usable_bounds.x, run->usable_bounds.y,
                    fallback_width, fallback_height
                };
            }
            int available_width = run->usable_bounds.w -
                estimated_frame.left - estimated_frame.right;
            int available_height = run->usable_bounds.h -
                estimated_frame.top - estimated_frame.bottom;
            int scaled_min_width = (int)(PLAYER_WINDOW_MIN_LOGICAL_WIDTH *
                                         display_content_scale + 0.5f);
            int scaled_min_height = (int)(PLAYER_WINDOW_MIN_LOGICAL_HEIGHT *
                                          display_content_scale + 0.5f);
            if (available_width < scaled_min_width) scaled_min_width = available_width;
            if (available_height < scaled_min_height) scaled_min_height = available_height;
            minimum_width = scaled_min_width < run->startup_window.width
                ? scaled_min_width : run->startup_window.width;
            minimum_height = scaled_min_height < run->startup_window.height
                ? scaled_min_height : run->startup_window.height;
            if (minimum_width < 1) minimum_width = 1;
            if (minimum_height < 1) minimum_height = 1;
        }
    }

    Uint32 win_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (!run->interactive_window) {
        win_flags |= SDL_WINDOW_HIDDEN;
    }

    run->window = player_ui_test_window_fails() ? NULL :
        SDL_CreateWindow(NK_APP_NAME, run->startup_window.width,
                         run->startup_window.height, win_flags);
    if (!run->window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        player_show_start_failure(run, NK_UI_STR(ADAPTER_START_WINDOW_FAILED));
        SDL_Quit();
        return 1;
    }
    SDL_Window *window = run->window;
    player_host_startup("windowCreated");
    player_host_set_window_icon(window);
    if (run->interactive_window && run->have_usable_bounds) {
        SDL_Rect usable = run->usable_bounds;
        player_apply_window_geometry(
            run->window, run->requested_window,
            (PlayerWindowRect){ usable.x, usable.y, usable.w, usable.h },
            estimated_frame, app->settings.launcher_window_position_valid,
            &run->startup_window);
    }
    /* Keep a useful minimum where the display permits it. On smaller displays
       the minimum shrinks to the available client area rather than covering
       the taskbar or extending onto a monitor that is no longer connected. */
    if (run->interactive_window)
        SDL_SetWindowMinimumSize(run->window, minimum_width, minimum_height);
    run->window_frame_measured = !run->interactive_window;
    if (run->interactive_window && run->have_usable_bounds) {
        run->window_frame_measured = player_refit_to_actual_frame(
            run->window, run->requested_window, run->usable_bounds,
            app->settings.launcher_window_position_valid, &run->startup_window);
    }

    if (run->interactive_window && app->settings.launcher_fullscreen) {
        run->applied_launcher_fullscreen = SDL_SetWindowFullscreen(run->window, true);
        if (!run->applied_launcher_fullscreen) {
            app->settings.launcher_fullscreen = false;
            snprintf(app->settings_notice, sizeof(app->settings_notice),
                     "Could not restore launcher fullscreen mode: %.72s",
                     SDL_GetError());
        }
    } else if (run->interactive_window &&
               app->settings.launcher_window_maximized) {
        SDL_MaximizeWindow(run->window);
    }

    run->renderer = SDL_CreateRenderer(run->window, NULL);
    if (!run->renderer) {
        fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        player_show_start_failure(run, NK_UI_STR(ADAPTER_START_RENDERER_FAILED));
        SDL_DestroyWindow(run->window);
        SDL_Quit();
        return 1;
    }
    char ui_error[256] = "";
    run->next_ui = player_ui_nk_create(run->renderer, run->window, app,
                                  ui_error, sizeof(ui_error));
    player_ui_test_set_next_ui(run->next_ui);
    /* A capture is a still picture: drawn at a held time, the waves and
       sweeps come out the same on every run (#2124), at the phase nk_ui
       holds them at for Reduce motion. */
    if (run->screenshot_path != NULL) player_ui_nk_hold_clock(run->next_ui, NK_UI_STILL_TIME_S);
    if (run->next_ui == NULL) {
        /* There is no other launcher to fall back to: say why, once, and
           stop. A build without the launcher's support needs building
           again; a missing file needs installing again. */
        char message[1024];
        player_launcher_unavailable_message(ui_error,
                                            !player_ui_nk_built_with_launcher(),
                                            message, sizeof(message));
        fprintf(stderr, "[PLAYER] LAUNCHER_UNAVAILABLE: %s\n", message);
        player_show_start_failure(run, message);
        SDL_DestroyRenderer(run->renderer);
        SDL_DestroyWindow(run->window);
        SDL_Quit();
        return 4;
    }
    player_ui_test_report_startup(&run->ui_test, run->next_ui);
    /* A capture draws --width x --height at --render-scale pixels each. */
    run->capture_pixel_width = (int)(run->override_w * run->capture_render_scale + 0.5f);
    run->capture_pixel_height = (int)(run->override_h * run->capture_render_scale + 0.5f);
    if (run->interactive_window) {
        int actual_width = run->startup_window.width;
        int actual_height = run->startup_window.height;
        if (!SDL_GetWindowSize(run->window, &actual_width, &actual_height)) {
            actual_width = run->startup_window.width;
            actual_height = run->startup_window.height;
        }
        app->window_width = actual_width > 0 ? actual_width : PLAYER_UI_DESIGN_WIDTH;
        app->window_height = actual_height > 0 ? actual_height : PLAYER_UI_DESIGN_HEIGHT;
    }


    if (!player_ui_test_create_target(&run->ui_test, run->renderer, run->capture_pixel_width,
                                      run->capture_pixel_height)) {
        player_ui_nk_destroy(run->next_ui);
        SDL_DestroyRenderer(run->renderer);
        SDL_DestroyWindow(run->window);
        SDL_Quit();
        return 1;
    }
    return PLAYER_RUN_CONTINUE;
}

/* Headless Screenshot Mode: draws one frame, saves it and ends the run. */
static int player_capture_screenshot(PlayerRun *run) {
    PlayerApp *app = &run->app;
    /* Headless Screenshot Mode */
    if (run->screenshot_path != NULL) {
        /* A capture that was not drawn at its size or not saved fails the run: a caller
           that trusts the exit code never takes a missing picture for a pass. */
        bool saved = false;
        SDL_Texture *target = SDL_CreateTexture(run->renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET,
                                                run->capture_pixel_width, run->capture_pixel_height);
        if (!target || !SDL_SetRenderTarget(run->renderer, target)) {
            fprintf(stderr, "[PLAYER] Failed creating the %dx%d screenshot target: %s\n",
                    run->capture_pixel_width, run->capture_pixel_height, SDL_GetError());
        } else {
            /* A library capture exits before player_loop_start. Queue the same
               checks for its first frame, without starting a worker that could
               finish between draws and change the captured badges. */
            if (app->active_view == VIEW_LIBRARY) {
                player_package_status_queue_all(app, run->package_status_requested,
                                                run->package_status_force_requested);
            }
            player_ui_test_delay_screenshot();
            player_render_active_ui(run, run->next_ui, app, run->renderer, run->window);
            saved = player_host_save_screenshot(run->renderer, run->screenshot_path);
            if (saved) {
                printf("[PLAYER] Screenshot saved to %s (%dx%d pixels, %dx%d layout)\n", run->screenshot_path,
                       run->capture_pixel_width, run->capture_pixel_height,
                       app->window_width, app->window_height);
            } else {
                fprintf(stderr, "[PLAYER] Failed saving screenshot to %s: %s\n", run->screenshot_path, SDL_GetError());
            }
        }
        if (target) {
            SDL_SetRenderTarget(run->renderer, NULL);
            SDL_DestroyTexture(target);
        }

        if (app->is_game_running) {
            printf("[PLAYER] Checking that the game is still running.\n");
            if (nk_launch_is_running(&app->launch_session)) {
                printf("[PLAYER] Child process is running. PID: %d\n", app->launch_session.process.process_id);
                if (nk_launch_stop(&app->launch_session)) {
                    printf("[PLAYER] Child process stopped cleanly after the screenshot.\n");
                } else {
                    fprintf(stderr, "[PLAYER] Child process has not ended yet after the "
                                    "screenshot.\n");
                }
            } else {
                int code = nk_launch_wait(&app->launch_session, 0);
                printf("[PLAYER] Child process exited with code %d\n", code);
            }
            player_app_finish_game_output(app);
            app->is_game_running = false;
        }

        player_ui_nk_destroy(run->next_ui);
        SDL_DestroyRenderer(run->renderer);
        SDL_DestroyWindow(run->window);
        SDL_Quit();
        return saved ? 0 : 1;
    }
    return PLAYER_RUN_CONTINUE;
}

static NkPadCandidate player_pad_candidate(SDL_Gamepad *pad) {
    SDL_Joystick *joy = pad ? SDL_GetGamepadJoystick(pad) : NULL;
    return (NkPadCandidate){pad ? SDL_GetGamepadID(pad) : 0,
                            joy ? SDL_GetNumJoystickAxes(joy) : 0,
                            joy ? SDL_GetNumJoystickHats(joy) : 0};
}

/* Only the selected pad asks Windows for a model. A connection log can be for
   another pad, and a disconnected pad no longer belongs to the list. */
static const char *player_pad_name(SDL_Gamepad *gamepad, bool *retry) {
    const char *name = SDL_GetGamepadName(gamepad);
    uint16_t vendor = SDL_GetGamepadVendor(gamepad);
    uint16_t product = SDL_GetGamepadProduct(gamepad);
    if (retry && input_settings_needs_pad_model(name, vendor, product) &&
        (PLAYER_UI_TEST_BUILD || nk_platform_host_kind() == NK_HOST_WINDOWS)) {
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        size_t pads = 0;
        SDL_JoystickID only = 0;
        for (int i = 0; ids && i < count; ++i) {
            if (!player_ui_test_pad_allowed(ids[i])) continue;
            ++pads;
            only = ids[i];
        }
        *retry = !ids;
        SDL_free(ids);
        if (pads == 1 && only == SDL_GetGamepadID(gamepad)) {
            uint16_t vendors[8], products[8];
            size_t listed = player_host_controller_ids(vendors, products,
                                                        sizeof(vendors) / sizeof(*vendors));
            product = input_settings_listed_product(vendor, product, vendors, products, listed, pads);
            *retry = input_settings_needs_pad_model(name, vendor, product);
        }
    }
    return input_settings_controller_name(name, vendor, product);
}

/* A failed open must leave both the working device and its Settings label intact.
 * Only publish the final selection after a scan, so prompts never show a transient pad.
 * Every controller that connects is opened and works (#4982), and the log names it, at
 * start-up too; a peer does not take the selection from the pad in use by arriving. */
static void player_pad_consider(PlayerRun *run, SDL_JoystickID id) {
    if (!id || !player_ui_test_pad_allowed(id) || SDL_GetGamepadFromID(id)) return;
    const NkPadCandidate current = player_pad_candidate(run->gamepad);
    SDL_Gamepad *next = SDL_OpenGamepad(id);
    if (!next) return;
    const NkPadCandidate candidate = player_pad_candidate(next);
    if (!nk_pad_should_keep_open(current, candidate)) {
        SDL_CloseGamepad(next);
        return;
    }
    printf("[PLAYER] Gamepad connected: %s\n", player_pad_name(next, NULL));
    if (nk_pad_should_select(current, candidate)) {
        if (run->gamepad) SDL_CloseGamepad(run->gamepad);   /* only a remote is ever replaced */
        run->gamepad = next;
    }
}

/* Windows can fill its list after the first frame. A change of pads starts a
   fresh lookup, even when the same pad stays in use. Leave prompts alone. */
static void player_pad_refresh_name(PlayerRun *run, bool restart) {
    PlayerSettings *settings = &run->app.settings;
    uint64_t now = SDL_GetTicks();
    bool retry = false;
    run->gamepad_name_retry = 0;
    if (!run->gamepad) return;
    if (restart) run->gamepad_name_deadline = now + 5000;
    if (now > run->gamepad_name_deadline) return;
    const char *name = player_pad_name(run->gamepad, &retry);
    if (retry) run->gamepad_name_retry = now + 1000;
    if (run->gamepad_logged != SDL_GetGamepadID(run->gamepad) ||
        strcmp(settings->controller_name, name) != 0) {
        snprintf(settings->controller_name, sizeof(settings->controller_name), "%s", name);
        run->gamepad_logged = SDL_GetGamepadID(run->gamepad);
        printf("[PLAYER] Gamepad in use: %s\n", settings->controller_name);
    }
}

/* The final selection's recognised name (#4481) labels Settings; no pad clears it. The log
 * says which pad is in use each time that changes (#4982). */
static void player_pad_publish(PlayerRun *run) {
    PlayerSettings *settings = &run->app.settings;
    if (!run->gamepad) {
        settings->controller_connected = false;
        settings->controller_name[0] = '\0';
        run->gamepad_logged = 0;
        run->gamepad_name_retry = 0;
        return;
    }
    settings->controller_connected = true;
    player_pad_refresh_name(run, true);
    player_ui_nk_note_gamepad(run->next_ui, SDL_GetGamepadID(run->gamepad), true);
}

/* A pad still open takes over the use from the one that went, before the others are opened. */
static void player_pad_rescan(PlayerRun *run, SDL_JoystickID removed) {
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && !run->gamepad && i < count; i++)
        if (ids[i] != removed) run->gamepad = SDL_GetGamepadFromID(ids[i]);
    for (int i = 0; ids && i < count; i++)
        if (ids[i] != removed) player_pad_consider(run, ids[i]);
    SDL_free(ids);
    player_pad_publish(run);
}

static void player_pad_setup_offer(PlayerRun *run);

static void player_pad_event(PlayerRun *run, const SDL_Event *event) {
    const SDL_JoystickID id = event->gdevice.which;
    if (event->type == SDL_EVENT_GAMEPAD_ADDED) {
        const SDL_JoystickID previous = run->gamepad ? SDL_GetGamepadID(run->gamepad) : 0;
        if (previous == id) return;
        player_pad_consider(run, id);
        if (run->gamepad && SDL_GetGamepadID(run->gamepad) == id) {
            /* Closing a remote need not deliver button-up events. Retire its
             * repeats and Select chord before handing prompts to the new pad. */
            if (previous) {
                player_ui_nk_note_gamepad(run->next_ui, previous, false);
                s_pad_select_held = false;
            }
            player_pad_publish(run);
        } else {
            player_pad_refresh_name(run, true);
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
               (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                nk_pad_axis_claims_use(event->gaxis.value))) {
        /* The pad pressed last, or steered with a stick or trigger pushed halfway, is the one
           in use (#4982): Settings names it and the prompts follow it, as they follow its
           press or move already. */
        SDL_Gamepad *used = SDL_GetGamepadFromID(event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN
                                                     ? event->gbutton.which
                                                     : event->gaxis.which);
        if (used && used != run->gamepad) {
            run->gamepad = used;
            player_pad_publish(run);
            player_pad_setup_offer(run);   /* "Set up again" is for the pad in use */
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_REMOVED) {
        SDL_Gamepad *gone = SDL_GetGamepadFromID(id);
        player_ui_nk_note_gamepad(run->next_ui, id, false);
        if (gone && gone != run->gamepad) {
            printf("[PLAYER] Gamepad disconnected: %s\n", player_pad_name(gone, NULL));
            SDL_CloseGamepad(gone);
        } else if (run->gamepad && SDL_GetGamepadID(run->gamepad) == id) {
            s_pad_select_held = false;
            printf("[PLAYER] Gamepad disconnected: %s\n", run->app.settings.controller_name);
            SDL_CloseGamepad(run->gamepad);
            run->gamepad = NULL;
            player_pad_rescan(run, id);
            return;
        }
        player_pad_refresh_name(run, true);
    }
}

/* ---- Controllers SDL has no layout for (#2576) ---- */

static const char *player_pad_mapping_add(void *user, const char *line) {
    (void)user;
    return SDL_AddGamepadMapping(line) < 0 ? SDL_GetError() : NULL;
}

/* The layouts the Controls page wrote, and those a person put in the file themselves. */
static void player_pad_mappings_load(void) {
    char path[NK_MAX_PATH];
    if (nk_pad_mappings_path(path, sizeof(path)) != NK_OK) return;
    const int taken = nk_pad_mappings_load(path, SDL_GetPlatform(), player_pad_mapping_add, NULL,
                                           stderr, "[PLAYER] ");
    if (taken > 0) printf("[PLAYER] %d controller layout(s) from " NK_PAD_MAPPINGS_FILE "\n", taken);
}

static void player_pad_guid(SDL_JoystickID id, char out[33]) {
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), out, 33);
}

/* A joystick SDL has no layout for that could be a controller: some devices that are none, such
   as a keyboard's extra keys, are joysticks to the system too. */
#define PLAYER_PAD_SETUP_MIN_BUTTONS 4
static bool player_pad_is_unknown(SDL_JoystickID id) {
    if (SDL_IsGamepad(id)) return false;
    /* A UI test never sees a joystick of the machine it runs on. */
    if (!player_ui_test_pad_allowed(id)) return false;
    SDL_Joystick *joystick = SDL_OpenJoystick(id);
    if (!joystick) return false;
    const bool controller = SDL_GetNumJoystickButtons(joystick) >= PLAYER_PAD_SETUP_MIN_BUTTONS;
    SDL_CloseJoystick(joystick);
    return controller;
}

/* What the Controls page offers: to set up a controller with no layout, or, with none of those,
   to set up again the one in use when its layout came from the page. */
static void player_pad_setup_offer(PlayerRun *run) {
    InputSettingsState *input = &run->app.input_settings;
    const SDL_JoystickID before = run->setup_offered;
    int count = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&count);
    run->setup_offered = 0;
    input->pad_setup_offer = INPUT_PAD_SETUP_OFFER_NONE;
    for (int i = 0; ids && i < count && !run->setup_offered; i++) {
        if (player_pad_is_unknown(ids[i])) run->setup_offered = ids[i];
    }
    SDL_free(ids);
    if (run->setup_offered) {
        input->pad_setup_offer = INPUT_PAD_SETUP_OFFER_NEW;
        if (run->setup_offered != before) {
            printf("[PLAYER] A controller with no known layout is connected; Settings > Controls sets it up\n");
        }
    } else if (run->gamepad) {
        char path[NK_MAX_PATH], guid[33];
        player_pad_guid(SDL_GetGamepadID(run->gamepad), guid);
        if (nk_pad_mappings_path(path, sizeof(path)) == NK_OK &&
            nk_pad_mappings_has(path, guid, SDL_GetPlatform())) {
            run->setup_offered = SDL_GetGamepadID(run->gamepad);
            input->pad_setup_offer = INPUT_PAD_SETUP_OFFER_AGAIN;
        }
    }
}

/* As it begins and as it ends: the releases of what the controller holds went to the setup, or
   will, and a button the launcher believes is down would swallow its next press. */
static void player_pad_setup_close(PlayerRun *run) {
    player_ui_nk_let_go(run->next_ui);
    s_pad_select_held = false;
    s_pad_back_hold.down = false;
    input_settings_pad_setup_cancel(&run->app.input_settings);
    if (run->setup_joystick) SDL_CloseJoystick(run->setup_joystick);
    run->setup_joystick = NULL;
}

static void player_pad_setup_begin(PlayerRun *run) {
    if (!run || !run->setup_offered) return;
    InputSettingsState *input = &run->app.input_settings;
    char guid[33];
    player_pad_setup_close(run);
    SDL_Joystick *joystick = SDL_OpenJoystick(run->setup_offered);
    player_pad_guid(run->setup_offered, guid);
    if (!joystick ||
        !input_settings_pad_setup_start(input, guid, SDL_GetJoystickName(joystick),
                                        SDL_GetNumJoystickAxes(joystick),
                                        SDL_GetNumJoystickButtons(joystick),
                                        SDL_GetNumJoystickHats(joystick))) {
        if (joystick) SDL_CloseJoystick(joystick);
        input_settings_set_note(input, NK_UI_STR(ADAPTER_CONTROL_SETUP_FAILED));
        input->note_error = true;
        return;
    }
    run->setup_joystick = joystick;
    input->pad_setup.known = SDL_IsGamepad(run->setup_offered);
    for (int i = 0; i < SDL_GetNumJoystickAxes(joystick); i++)
        input_settings_pad_setup_axis(input, i, SDL_GetJoystickAxis(joystick, i));
    for (int i = 0; i < SDL_GetNumJoystickButtons(joystick); i++)
        input_settings_pad_setup_button(input, i, SDL_GetJoystickButton(joystick, i));
    for (int i = 0; i < SDL_GetNumJoystickHats(joystick); i++)
        input_settings_pad_setup_hat(input, i, SDL_GetJoystickHat(joystick, i));
}

/* True when the event was the setup's: an input of the controller being set up, which is no
   press for the launcher, also when SDL already has a layout for it. */
static bool player_pad_setup_event(PlayerRun *run, const SDL_Event *event) {
    InputSettingsState *input = &run->app.input_settings;
    if (event->type == SDL_EVENT_JOYSTICK_ADDED || event->type == SDL_EVENT_JOYSTICK_REMOVED) {
        if (event->type == SDL_EVENT_JOYSTICK_REMOVED && run->setup_joystick &&
            event->jdevice.which == SDL_GetJoystickID(run->setup_joystick)) {
            player_pad_setup_close(run);
            input_settings_set_note(input, NK_UI_STR(ADAPTER_CONTROL_SETUP_GONE));
            input->note_error = true;
        }
        player_pad_setup_offer(run);
        return false;
    }
    if (event->type == SDL_EVENT_GAMEPAD_ADDED || event->type == SDL_EVENT_GAMEPAD_REMOVED) {
        player_pad_setup_offer(run);   /* player_pad_event has chosen the controller by now */
        return false;
    }
    if (!run->setup_joystick || !input_settings_pad_setup_active(input)) return false;
    const SDL_JoystickID id = SDL_GetJoystickID(run->setup_joystick);
    switch (event->type) {
    case SDL_EVENT_JOYSTICK_AXIS_MOTION:
        if (event->jaxis.which != id) return false;
        input_settings_pad_setup_axis(input, event->jaxis.axis, event->jaxis.value);
        return true;
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
    case SDL_EVENT_JOYSTICK_BUTTON_UP:
        if (event->jbutton.which != id) return false;
        input_settings_pad_setup_button(input, event->jbutton.button, event->jbutton.down);
        return true;
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
        if (event->jhat.which != id) return false;
        input_settings_pad_setup_hat(input, event->jhat.hat, event->jhat.value);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: return event->gbutton.which == id;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return event->gaxis.which == id;
    default: return false;
    }
}

/* Every step is answered: SDL takes the layout at once (the controller then connects as any
   other does), and the file keeps it for the next start and for games. */
static void player_pad_setup_finish(PlayerRun *run) {
    InputSettingsState *input = &run->app.input_settings;
    char line[NK_PAD_MAPPING_LINE_MAX], path[NK_MAX_PATH], note[320];
    char why[160] = "there is no settings folder";
    const bool made = input_settings_pad_setup_line(input, SDL_GetPlatform(), line, sizeof(line)) &&
                      SDL_AddGamepadMapping(line) >= 0;
    if (!made) {
        fprintf(stderr, "[PLAYER] The controller's layout was refused: %s\n", SDL_GetError());
        snprintf(note, sizeof(note), "%s", NK_UI_STR(ADAPTER_CONTROL_SETUP_FAILED));
    }
    const bool saved = made && nk_pad_mappings_path(path, sizeof(path)) == NK_OK &&
                       nk_pad_mappings_save(path, line, why, sizeof(why)) == NK_OK;
    if (saved) {
        printf("[PLAYER] A controller's layout is saved in " NK_PAD_MAPPINGS_FILE "\n");
        snprintf(note, sizeof(note), "%s", NK_UI_STR(ADAPTER_CONTROL_SETUP_DONE));
    } else if (made) {
        fprintf(stderr, "[PLAYER] " NK_PAD_MAPPINGS_FILE " is not saved: %s\n", why);
        snprintf(note, sizeof(note), NK_UI_STR(ADAPTER_CONTROL_SETUP_NOT_SAVED), why);
    }
    player_pad_setup_close(run);
    input_settings_set_note(input, note);
    input->note_error = !saved;
    /* SDL's event for the controller it knows now brings the next offer (player_pad_setup_event). */
}

/* Once a frame. Leaving the page, by any way out, ends it. */
static void player_frame_pad_setup(PlayerRun *run) {
    InputSettingsState *input = &run->app.input_settings;
    if (run->app.wizard.mapping && !input_settings_pad_setup_active(input)) {
        run->app.wizard.mapping = false;
        if (run->app.active_view == VIEW_CONTROLLER_SETTINGS)
            player_app_set_view(&run->app, VIEW_SETUP_WIZARD);
    }
    if (!run->setup_joystick) return;
    if (!input_settings_pad_setup_active(input) || run->app.active_view != VIEW_CONTROLLER_SETTINGS) {
        player_pad_setup_close(run);
        return;
    }
    input_settings_pad_setup_tick(input, (int)(run->frame_delta_ms < 100u ? run->frame_delta_ms : 100u));
    if (!input_settings_pad_setup_active(input)) {
        player_pad_setup_close(run);   /* its right button was held */
    } else if (input->pad_setup.stage == INPUT_PAD_SETUP_DONE) {
        player_pad_setup_finish(run);
    } else if (input->pad_setup.stage == INPUT_PAD_SETUP_TIMED_OUT) {
        player_pad_setup_close(run);
        input_settings_set_note(input, NK_UI_STR(ADAPTER_CONTROL_SETUP_TIMED_OUT));
        input->note_error = true;
    }
}

/* Whether a pad button event comes from a device that is not open (#4517). */
static bool player_pad_button_is_stale(const SDL_Event *event) {
    if (event->type != SDL_EVENT_GAMEPAD_BUTTON_DOWN && event->type != SDL_EVENT_GAMEPAD_BUTTON_UP)
        return false;
    return nk_pad_event_from_closed_pad(SDL_GetGamepadFromID(event->gbutton.which) != NULL,
                                        event->gbutton.which);
}

/* Closes every pad the launcher opened, the one in use included. */
static void player_pad_close_all(PlayerRun *run) {
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; i++) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (pad && pad != run->gamepad) SDL_CloseGamepad(pad);
    }
    SDL_free(ids);
    if (run->gamepad) SDL_CloseGamepad(run->gamepad);
    run->gamepad = NULL;
}

/* Select a controller, start the background jobs and draw the first frame. */
static void player_loop_start(PlayerRun *run) {
    PlayerApp *app = &run->app;
    app->declines_on_worker = true; /* content_import_discard_poll */
    app->defer_program_checks = true;
    player_pad_mappings_load();
    player_ui_test_attach_start_pads(&run->ui_test);
    player_pad_rescan(run, 0);
    player_pad_setup_offer(run);
    run->package_status_round = 1u;
    player_package_status_queue_all(app, run->package_status_requested,
                                   run->package_status_force_requested);
    run->last_package_cache_generation =
        app->runtime_package_cache_generation;
    run->last_package_selection = app->selected_game_index;
    run->last_package_scan_tick = SDL_GetTicks();
    (void)player_package_status_start_next(
        app, run->next_ui, &run->package_status_job, run->package_status_requested,
        run->package_status_force_requested, run->build_check_disc_id,
        run->build_check_session_generation, run->build_check_cache_generation,
        &run->build_check_pending, run->package_status_round);

    /* A Rebuild all queue the last session left resumes, and a scan says which
       games an older Nakagawa built (the prompt follows it once per update). */
    (void)player_app_rebuild_queue_load(app);
    app->outdated.scan_requested = true;
    app->enable_focus_handoff = run->interactive_window;
    player_ui_test_apply_update_settings(app);
    /* The one check at start, only when the user turned it on (off by default). */
    if (app->update_check_available && app->settings.check_updates_at_start && !nk_offline()) {
        app->update.from_start = true;
        player_update_start(app, PLAYER_UPDATE_JOB_CHECK);
    }
    run->running = true;
    run->last_tick = SDL_GetTicks();
    /* The first frame is rendered before the event wait. A bounded wait keeps
       process-exit monitoring alive while the user is idle; staging progress
       and normal input still wake the loop immediately. */
    player_ui_test_begin_first_frame(&run->ui_test);
    player_ui_opening(run->next_ui)->loading = run->package_status_job != NULL;
    /* The launcher music (#2207) starts with the first frame, so that frame
       already shows its state; a game the player was started with keeps it
       stopped. */
    player_ui_nk_update_music(run->next_ui, app);
    player_render_active_ui(run, run->next_ui, app, run->renderer, run->window);
    player_note_seen(app, run->next_ui, false);
    if (run->interactive_window && run->have_usable_bounds && !run->window_frame_measured) {
        run->window_frame_measured = player_refit_to_actual_frame(
            run->window, run->requested_window, run->usable_bounds,
            app->settings.launcher_window_position_valid, &run->startup_window);
    }
    player_ui_test_end_first_frame(&run->ui_test, app, run->renderer, k_invalid_disc_message);
    player_app_report_android_start(app, nk_platform_host_kind() == NK_HOST_ANDROID,
                                    player_ui_opening(run->next_ui)->welcome);
}

/* The start of a frame: update state, the UI-test script step, and the tick. */
static void player_frame_begin(PlayerRun *run) {
    PlayerApp *app = &run->app;
    player_achievements_sync_transport(run);
    player_ach_http_poll(run);
    if (run->achievements && app->settings.achievements_enabled) {
        nk_ach_idle(run->achievements);
        player_achievements_collect_events(run);
        player_achievements_pump_badges(run);
        if (app->achievements_signed_in) {
            player_achievements_replay_saved(run);
        } else if (!run->achievements_login_pending && !run->achievements_signout_pending &&
                   nk_ach_token_login_due(run->achievements, SDL_GetTicks())) {
            /* A sign-in at start that reached no server: the stored token again. */
            player_achievements_sign_in_stored(run);
        }
    }
    if (run->guest_memory_channel_active &&
        nk_platform_guest_memory_channel_serving(&run->guest_memory_channel) < 0) {
        player_app_set_achievements_start_status(
            app, "The local guest-memory channel stopped; achievements are off for this run.");
        player_achievements_release_channel(run);
    }
    /* The runtime opens the channel at its start, before its window exists. A game whose window
       is up without having opened it ignores the channel (a package built before it, or
       without it): no frame will ever arrive, so the achievements are not left looking live. */
    if (run->guest_memory_channel_active && !run->guest_memory_channel_checked &&
        app->is_game_running && app->child_window_ready) {
        run->guest_memory_channel_checked = true;
        if (!nk_platform_guest_memory_channel_runtime_attached(&run->guest_memory_channel)) {
            fprintf(stderr, "[PLAYER] RetroAchievements: the game's runtime did not open the "
                            "guest-memory channel\n");
            player_app_set_achievements_start_status(
                app, "This game's package does not support achievements; rebuild it to track "
                     "them.");
            player_achievements_stop_channel(run);
        }
    }
    player_update_poll(app);
    player_news_poll(app);
    player_online_play_list_poll(app);
    player_counts_poll(app);
    player_cheat_db_poll(app);
    player_cheat_db_show(app);
    player_steam_art_tick(app, &run->steam_art_job, run->steam_art_key);
    player_online_check_tick(app);
    player_report_poll(app);
    player_ui_test_report_update_phase(&run->ui_test, app);
    /* A worker that could not queue its own completion has no other way
       to report it; apply its result before anything reads the pending
       state this frame. */
    const bool package_status_was_running = run->package_status_job != NULL;
    player_package_status_recover_lost_handoff(
        app, &run->package_status_job, run->package_status_requested,
        run->package_status_force_requested, run->build_check_disc_id,
        &run->build_check_session_generation,
        &run->build_check_cache_generation,
        &run->build_check_pending);
    if (package_status_was_running && !run->package_status_job) {
        run->last_package_scan_tick = SDL_GetTicks();
    }
    if (player_ui_test_active(&run->ui_test)) {
        player_ui_test_note_work(&run->ui_test,
                                 run->package_status_job ? run->package_status_job->round : 0u,
                                 run->package_status_round, s_count_job != NULL);
        player_ui_test_step_script(&run->ui_test, app, run->window, &run->running,
                                   run->package_status_job != NULL || s_cheat_db_job != NULL,
                                   player_page_seen(app, run->next_ui));
    }
    uint64_t now_tick = SDL_GetTicks();
    uint32_t delta_ms = (uint32_t)(now_tick >= run->last_tick ? (now_tick - run->last_tick) : 0);
    run->last_tick = now_tick;
    delta_ms = player_ui_test_frame_delta(&run->ui_test, delta_ms);
    run->frame_delta_ms = delta_ms;
    if (app->active_view == VIEW_CONTROLLER_SETTINGS && input_settings_is_capturing(&app->input_settings)) {
        input_settings_update_capture(&app->input_settings, delta_ms > 0 ? delta_ms : 1);
    }
    player_ui_nk_hold_sticks(run->next_ui,
                             app->active_view == VIEW_CONTROLLER_SETTINGS &&
                                 input_settings_reads_sticks(&app->input_settings));
    /* The Controls page has no Save step: a binding, a reset or a stick setting
       changed last frame is written to the input profile now (#1299). */
    (void)input_settings_save_if_dirty(&app->input_settings);
}

static void player_run_ask_cover_art(PlayerRun *run) {
    player_cover_art_ask_client(&run->app, &run->cover_art);
}

/* Whether the player can see the launcher's window now: minimised, hidden or covered is not
   seen. A run with no interactive window (a screenshot, a UI test) has a window no one looks
   at, kept hidden: it counts as seen unless its script minimised it (WINDOW_MINIMIZED). */
static bool player_run_window_seen(const PlayerRun *run) {
    SDL_WindowFlags flags = run->interactive_window
        ? (run->window ? SDL_GetWindowFlags(run->window) : 0)
        : player_ui_test_window_flags(&run->ui_test);
    return (flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) == 0;
}

/* This pass's pace (player_launcher_pace, #3740), from the window's state now: minimised,
   hidden or covered is not seen; input focus is focused. */
static PlayerLauncherPace player_run_pace(PlayerRun *run, uint32_t ui_wait_ms) {
    SDL_WindowFlags flags = run->window ? SDL_GetWindowFlags(run->window) : 0;
    bool focused = (flags & SDL_WINDOW_INPUT_FOCUS) != 0;
    return player_launcher_pace(run->interactive_window, player_run_window_seen(run), focused,
                                run->app.is_game_running, ui_wait_ms);
}

/* Windows runs its own loop while the window is dragged or resized (#4308): the frame loop
   below does not run, so nothing is drawn or advanced until the button is let go. SDL sends
   SDL_EVENT_WINDOW_EXPOSED from that loop on the main thread, and SDL_events.h allows an event
   watch to redraw the window from it. The watch redraws what the frame loop would draw from
   the state now; input and worker events still wait for the frame loop. */
static void player_redraw_from_expose(PlayerRun *run) {
    static bool redrawing = false;
    if (redrawing || run->expose_action_pending) return;
    redrawing = true;
    PlayerApp *app = &run->app;
    /* The progress the frame loop copies from its worker jobs, copied here too. */
    if (run->staging_job && !run->staging_job->completion_handled) {
        sync_staging_progress(app, run->staging_job);
    }
    if (run->psn_job) sync_psn_progress(app, run->psn_job);
    if (run->disc_check_job) sync_disc_check_progress(app, run->disc_check_job);
    /* An expose says the window should be redrawn: the frame is presented even when its draw
       list is the same (as the frame loop does for any event). The watch runs inside SDL's
       event dispatch, so a UI action the draw produces (a dialog, a launch) is not applied
       here: it waits for the frame loop (player_frame_render). */
    PlayerUiAction action = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    /* Mode and part indices refer to the page that produced them. A redraw can
       itself change the view, so remember that page before rendering. */
    run->expose_flow_serial = app->content_flow_serial;
    memcpy(run->expose_enhanced_disc, app->enhanced_page_disc, sizeof(run->expose_enhanced_disc));
    player_ui_nk_request_present(run->next_ui);
    if (player_ui_nk_view_active(run->next_ui, app)) {
        const bool acts = player_frame_acts(run->next_ui);
        player_ui_nk_set_window_seen(run->next_ui, player_run_window_seen(run));
        (void)player_ui_nk_render(run->next_ui, app, run->renderer, run->window, &action);
        player_note_seen(app, run->next_ui, acts);
    }
    /* Rendering can fail after the UI commits its action. */
    if (action.kind != PLAYER_UI_ACTION_NONE) {
        run->expose_action = action;
        run->expose_action_pending = true;
        run->expose_action_disc[0] = '\0';
        run->expose_action_image[0] = '\0';
        if (player_ui_action_names_game(&action) && action.title_index < (size_t)app->game_count) {
            const GameRecord *game = &app->games[action.title_index];
            snprintf(run->expose_action_disc, sizeof(run->expose_action_disc), "%s", game->disc_id);
            snprintf(run->expose_action_image, sizeof(run->expose_action_image), "%s",
                     game->iso_path);
        }
    }
    redrawing = false;
}

/* Leaving and reopening even the same page starts a new flow. Switching games
   within Enhanced options can instead change only the disc (#4478). */
static bool player_expose_action_current(const PlayerRun *run) {
    if (run->expose_action.kind != PLAYER_UI_ACTION_SETTINGS) return true;
    switch ((PlayerUiSettingsOp)run->expose_action.primary) {
        case PLAYER_UI_SETTINGS_SET_PLAY_MODE:
        case PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE:
        case PLAYER_UI_SETTINGS_SET_ENHANCED_PART:
        case PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART:
        case PLAYER_UI_SETTINGS_STEP_RENDER_SCALE:
            return run->app.active_view == VIEW_ACE_SETTINGS &&
                   run->app.content_flow_serial == run->expose_flow_serial &&
                   strcmp(run->app.enhanced_page_disc, run->expose_enhanced_disc) == 0;
        default:
            return true;
    }
}

/* The library can change between the redraw and the frame that applies its action, so a
   position the redraw drew is no longer the game it named (#4555). The game is found again
   by its disc ID and image; false when it is gone. */
static bool player_expose_action_find_game(PlayerRun *run) {
    if (!player_ui_action_names_game(&run->expose_action)) return true;
    int index = run->expose_action_disc[0]
        ? player_app_find_game_by_image(&run->app, run->expose_action_disc,
                                        run->expose_action_image)
        : -1;
    if (index < 0) return false;
    run->expose_action.title_index = (size_t)index;
    return true;
}

/* Applies the action the expose redraw held, unless what it was drawn for is gone. */
static void player_apply_expose_action(PlayerRun *run) {
    if (!player_expose_action_current(run)) {
        player_dev_log_add(&run->app, "ui",
                           "dropped a held Enhanced options choice: its page is gone");
        player_ui_test_report_held_action_dropped(&run->app, run->expose_enhanced_disc);
    } else if (!player_expose_action_find_game(run)) {
        player_dev_log_add(&run->app, "ui", "dropped a held action: its game %s left the library",
                           run->expose_action_disc[0] ? run->expose_action_disc : "(unknown)");
        player_ui_test_report_held_action_dropped(&run->app, run->expose_action_disc);
    } else {
        player_ui_nk_apply_action(run, &run->app, &run->expose_action);
    }
}

static bool player_window_expose_watch(void *userdata, SDL_Event *event) {
    PlayerRun *run = (PlayerRun *)userdata;
    player_host_frame_event(event, player_event_is_press(event));
    if (event->type == SDL_EVENT_WINDOW_EXPOSED && run && run->window && run->renderer &&
        run->next_ui) {
        player_redraw_from_expose(run);
    }
    /* A watch's return value is ignored; the event stays in the queue. */
    return true;
}

/* The next event that is already there. After a press it is never another press: the frame in
   which the first one acts comes before it, or what a key answers at once (Back, a shortcut, a
   page turn) would put another control under that press. While it waits, SDL is not asked for
   more: a device that always has something new would keep the frame away. */
static bool player_next_event(PlayerRun *run, SDL_Event *event) {
    if (!player_ui_nk_press_waits(run->next_ui)) return SDL_PollEvent(event);
    if (SDL_PeepEvents(event, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) != 1) return false;
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_PEN_DOWN:
        return false;
    default:
        return SDL_PeepEvents(event, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1;
    }
}

/* Waits for and dispatches the frame's input and worker events. */
static void player_frame_events(PlayerRun *run) {
    PlayerApp *app = &run->app;
    bool close_request_handled_in_batch = false;
    SDL_Event event;
    /* Anything still moving (a scroll's momentum, an easing ring, rule
       or fill) draws at the display's rate until it settles, and the waves at their
       30 Hz; otherwise the loop wakes for input or every 50 ms. A launcher
       behind a running game or out of sight wakes no more than every
       PLAYER_LAUNCHER_AWAY_WAIT_MS (player_run_pace). */
    uint32_t ui_wait_ms = player_ui_nk_view_active(run->next_ui, app)
                              ? player_ui_nk_wait_ms(run->next_ui, 50u) : 50u;
    uint64_t *wait_ns = player_host_wait_ns();
    uint64_t start = wait_ns ? SDL_GetTicksNS() : 0;
    bool event_available;
    /* A press can wait from the last frame, whose controls had no place yet: it acts in the next
       one. Once only, so that a launcher that draws nothing still hears everything. */
    run->press_drawn = !run->press_drawn && player_ui_nk_press_waits(run->next_ui);
    if (run->press_drawn) SDL_PumpEvents();
    event_available = run->press_drawn
        ? player_next_event(run, &event)
        : SDL_WaitEventTimeout(&event, (Sint32)player_run_pace(run, ui_wait_ms).wait_ms);
    if (wait_ns) *wait_ns += SDL_GetTicksNS() - start;
    if (event_available) {
        /* Input, a window or device change, or a worker's result: this pass's frame is
           presented even if its draw list is the same (player_launcher_present_due). */
        player_ui_nk_request_present(run->next_ui);
        do {
            /* A pad arriving or leaving updates the player's state first: the
               launcher also takes these events for its prompts, and a consumed
               event left Settings and the wizard saying "keyboard and mouse"
               with a controller attached. A press or a stick pushed halfway makes its
               pad the one in use (#4982) before it reaches the launcher. */
            if (event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED ||
                event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION)
                player_pad_event(run, &event);
            if (player_pad_setup_event(run, &event)) continue;
            /* A press or release queued by a device that is closed now (a remote the
               controller just replaced) is dropped: it is no one's input now (#4517). */
            if (!player_pad_button_is_stale(&event) &&
                !player_dispatch_ui_event(app, run->next_ui, run->window, &run->running,
                                          &close_request_handled_in_batch,
                                          &event)) {
                switch (event.type) {
                case SDL_EVENT_USER:
                    if (event.user.code == PLAYER_ACH_HTTP_EVENT_CODE &&
                        event.user.data1 == run) {
                        player_ach_http_poll(run);
                        if (run->achievements && app->settings.achievements_enabled)
                            nk_ach_idle(run->achievements);
                        player_achievements_collect_events(run);
                    } else if (run->package_status_job &&
                        event.user.data1 == run->package_status_job &&
                        event.user.code == PLAYER_PACKAGE_STATUS_EVENT_CODE) {
                        player_package_status_finish(
                            app, &run->package_status_job,
                            run->package_status_requested,
                            run->package_status_force_requested,
                            run->build_check_disc_id,
                            &run->build_check_session_generation,
                            &run->build_check_cache_generation,
                            &run->build_check_pending);
                        if (!run->package_status_job) {
                            run->last_package_scan_tick = SDL_GetTicks();
                        }
                    } else if (run->psn_job && event.user.data1 == run->psn_job) {
                        if (event.user.code == PLAYER_STAGING_EVENT_PROGRESS) {
                            sync_psn_progress(app, run->psn_job);
                        } else if (event.user.code == PLAYER_STAGING_EVENT_COMPLETE) {
                            finish_psn_job(app, run->psn_job);
                        }
                    } else if (run->disc_check_job && event.user.data1 == run->disc_check_job) {
                        if (event.user.code == PLAYER_STAGING_EVENT_PROGRESS) {
                            sync_disc_check_progress(app, run->disc_check_job);
                        } else if (event.user.code == PLAYER_STAGING_EVENT_COMPLETE) {
                            finish_disc_check_job(app, &run->disc_check_job);
                        }
                    } else if (event.user.data1 == run->staging_job) {
                        if (app->active_view == VIEW_ERROR ||
                            (run->staging_job && run->staging_job->completion_handled)) {
                            /* The frame poll finishes it after dismissal, or already did. */
                        } else if (event.user.code == PLAYER_STAGING_EVENT_PROGRESS) {
                            sync_staging_progress(app, run->staging_job);
                        } else if (event.user.code == PLAYER_STAGING_EVENT_COMPLETE) {
                            sync_staging_progress(app, run->staging_job);
                            finish_staging_job(app, run->staging_job);
                            player_package_status_queue_game(
                                app, app->selected_game_index, true,
                                run->package_status_requested,
                                run->package_status_force_requested);
                        }
                    }
                    break;
                default:
                    break;
                }
            }
            player_ui_test_event_handled(&run->ui_test, &event);
        } while (player_next_event(run, &event));
    }
    if (run->gamepad_name_retry && SDL_GetTicks() >= run->gamepad_name_retry)
        player_pad_refresh_name(run, false);
}

/* Tell the host when the package build starts, moves or ends (#5103): Android keeps it going in
   a foreground service with its progress. Only a change is sent. */
static void player_build_host_tick(PlayerRun *run) {
    PackageBuildHostState now;
    package_builder_host_state(&run->app.build_session, &now);
    PlayerApp *app = &run->app;
    if (app->active_view == VIEW_SETUP_WIZARD) {
        app->wizard.controls = player_wizard_controller(app);
        if (!app->wizard.controls && app->wizard.step == WIZARD_STEP_CONTROLS)
            player_app_wizard_next(app);
    }
    bool setup = nk_platform_host_kind() == NK_HOST_ANDROID && app->active_view == VIEW_SETUP_WIZARD &&
                 app->wizard.extraction_complete && !strcmp(app->build_session.disc_id, app->inspecting_game.disc_id);
    /* Ask on Play, once Android knows the build is running. Updates has its own question. */
    if (setup && now.running && run->build_host_state.running &&
        app->wizard.step == WIZARD_STEP_PLAY && !app->wizard.notifications) {
        app->wizard.notifications = true;
        player_host_setup_notifications(true);
    }
    if (!package_builder_host_state_changed(&run->build_host_state, &now)) return;
    player_host_build_state(now.running, now.title, now.percent, now.process_id, setup);
    run->build_host_state = now;
}

/* While Local play, or Online play with a server on the home network, is on, ask the host at
   most once a second whether sockets may reach the home network (#5103), so Settings says so when
   Android refuses. The answer changes only in Android's own prompt or settings. While Local play
   hosts, also ask whether this device still has the address it hosts at (#5662), which changes
   with the network it is on. */
#define PLAYER_LOCAL_NETWORK_CHECK_MS 1000u

static void player_local_network_tick(PlayerRun *run) {
    PlayerApp *app = &run->app;
    if (player_app_take_local_network_ask(app)) {
        player_host_ask_local_network();
        run->local_network_checked_ms = 0;
    }
    if (app->discovery_requested) {
        if (player_run_window_seen(run))
            player_app_discovery_tick(app, SDL_GetTicks(), player_host_local_network_allowed());
        else if (app->discovery.open)
            player_app_discovery_stop(app);
    }
    if (nk_offline() || !player_app_uses_local_network(&app->settings)) {
        app->local_network_refused = false;
        app->local_play_address_gone = false;
        run->local_network_checked_ms = 0;
        return;
    }
    const uint64_t now = SDL_GetTicks();
    if (run->local_network_checked_ms != 0 &&
        now - run->local_network_checked_ms < PLAYER_LOCAL_NETWORK_CHECK_MS) {
        return;
    }
    run->local_network_checked_ms = now ? now : 1u;
    app->local_network_refused = !player_host_local_network_allowed();
    player_app_check_local_play_address(app);
}

/* Services what the UI asked for and the background jobs: dialogs, staging, disc
   checks, package status and builds. */
static void player_frame_requests(PlayerRun *run) {
    PlayerApp *app = &run->app;
    player_collection_poll(app);
    player_host_poll_game_folder();
    /* A renderer control asked for the host file dialog. The renderer has
       no window handle and must stay free of platform dialog calls, so the
       request is serviced here. */
    if (app->request_file_picker) {
        const bool folder = app->request_game_folder;
        app->request_game_folder = false;
        const unsigned serial = player_begin_disc_pick(app, run->next_ui);
        app->request_file_picker = false;
        if (!serial) {
            /* The one on screen answers. */
        } else if (player_ui_test_active(&run->ui_test)) {
            /* The UI test's picker stays open until its script answers it, as a dialog does. */
            player_ui_test_open_picker(folder ? on_game_folder : on_file_dialog_callback, (void *)(uintptr_t)serial, true);
        } else {
            trigger_file_picker(run->window, app, serial, folder);
        }
    }
    player_ui_test_answer_open_picker();
    if (!app->wizard.is_extracting && !app->psn_conversion_active &&
        (player_view_is_library(app->active_view) ||
         (app->active_view == VIEW_SETUP_WIZARD && app->wizard.step == WIZARD_STEP_SELECT_GAME))) {
        player_app_finish_content_import(app, false);
    }
    if (!player_nickname_question_open(app, run->next_ui)) {
        /* The pick takes precedence over a completed copy's card. */
        player_take_disc_pick(run->next_ui, app);
        content_import_poll(app);
        if (!player_ui_nk_question_open(run->next_ui, app)) {
            content_import_start_next(app);
            content_import_show_ready(app, s_disc_picker_open);
        }
    }
    content_import_discard_poll(app);
    /* A held drop, or the rest of a batch, when the library is showing again and asks nothing. One
       dropped over the nickname question also opens where it was dropped, once that is answered. */
    if ((player_view_is_library(app->active_view) ||
         (app->drop_held && app->active_view == app->drop_held_view)) &&
        !player_app_page_is_held(app) && !app->drop_active &&
        !player_nickname_question_open(app, run->next_ui) &&
        !player_ui_nk_question_open(run->next_ui, app) &&
        (app->drop_long_pending || app->drop_next < app->drop_count)) {
        app->drop_held = false;
        player_app_drop_show_refusal(app);
        player_open_next_dropped_disc(app);
    }
    if (app->request_font_folder_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->request_font_folder_picker = false;
            trigger_font_folder_picker(run->window, app, player_begin_font_pick(app, run->next_ui));
        } else {
            /* As the disc picker's, above. */
            static unsigned s_test_font_serial;
            if (!s_test_font_serial) s_test_font_serial = player_begin_font_pick(app, run->next_ui);
            if (player_ui_test_answer_picker(on_font_files_dialog_callback,
                                             (void *)(uintptr_t)s_test_font_serial)) {
                app->request_font_folder_picker = false;
                s_test_font_serial = 0u;
            }
        }
    }
    player_take_font_pick(run->next_ui, app);
    if (app->request_cheat_db_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->request_cheat_db_picker = false;
            player_host_show_picker(PLAYER_HOST_PICK_CHEAT_DB, run->window, NULL,
                                    player_cheat_db_file_picked, NULL);
        } else if (player_ui_test_answer_picker(player_cheat_db_file_picked, NULL)) {
            app->request_cheat_db_picker = false;
        }
    }
    player_cheat_db_poll_picker(app);
    static unsigned s_test_save_serial;
    if (!run->running || app->should_quit) {
        /* Closing: a worker can still read the picked folder, so player_shutdown lets go of it
           after that has ended. */
        app->request_save_folder_picker = false;
    } else if ((app->request_save_folder_picker || s_save_request) &&
               !player_ui_nk_holds_save_pick(run->next_ui, app) &&
               !player_ui_nk_save_pick_waits(run->next_ui, app)) {
        player_release_save_folder(run->next_ui);
        player_ui_nk_cancel_save_pick(run->next_ui, app);
        s_test_save_serial = 0u;
    } else if (s_save_request || (app->request_save_folder_picker &&
               nk_platform_host_kind() == NK_HOST_ANDROID && !player_ui_test_active(&run->ui_test))) {
        if (!player_ui_nk_save_pick_waits(run->next_ui, app)) player_poll_save_tree(run->next_ui, app);
    } else if (app->request_save_folder_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->request_save_folder_picker = false;
            trigger_save_folder_picker(run->window, app,
                                       player_begin_save_pick(app, run->next_ui));
        } else {
            /* As the disc picker's, above; leaving the page withdraws the request. */
            if (!s_test_save_serial) s_test_save_serial = player_begin_save_pick(app, run->next_ui);
            if (player_ui_test_answer_picker(on_save_dialog_callback,
                                             (void *)(uintptr_t)s_test_save_serial)) {
                app->request_save_folder_picker = false;
                s_test_save_serial = 0u;
            }
        }
    }
    player_take_save_folder_pick(run->next_ui, app);
    player_poll_save_copy(run->next_ui, app, run->running && !app->should_quit);
    if (app->request_disc_list_picker) {
        app->request_disc_list_picker = false;
        unsigned serial = player_app_pick_begin(app, PLAYER_PICK_DISC_LIST,
                                                 player_ui_nk_nav_serial(run->next_ui));
        SDL_LockSpinlock(&s_disc_list_lock);
        bool older = player_pick_reply_begin(&s_disc_list_reply, serial);
        SDL_UnlockSpinlock(&s_disc_list_lock);
        if (older) player_app_pick_dropped(app, PLAYER_PICK_DISC_LIST, "a newer request replaced it");
        if (player_ui_test_active(&run->ui_test)) {
            player_ui_test_open_picker(on_disc_list_dialog, (void *)(uintptr_t)serial, false);
        } else {
            player_host_show_picker(PLAYER_HOST_PICK_DISC_LIST, run->window, player_picker_start(app),
                                    on_disc_list_dialog, (void *)(uintptr_t)serial);
        }
    }
    player_take_disc_list(run->next_ui, app);
    if (app->android_export.request_apk_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->android_export.request_apk_picker = false;
            trigger_apk_picker(run->window, app, player_begin_apk_pick(app, run->next_ui));
        } else {
            /* The UI test's PICK_FILE answers it, through the same hand-off. */
            static unsigned s_test_apk_serial;
            if (!s_test_apk_serial) s_test_apk_serial = player_begin_apk_pick(app, run->next_ui);
            if (player_ui_test_answer_picker(on_apk_dialog_callback,
                                             (void *)(uintptr_t)s_test_apk_serial)) {
                app->android_export.request_apk_picker = false;
                s_test_apk_serial = 0u;
            }
        }
    }
    player_take_apk_pick(run->next_ui, app);
    if (app->android_file.request_picker) {
        const unsigned serial = player_begin_android_file_pick(app, run->next_ui);
        app->android_file.request_picker = false;
        if (!serial) {
            /* The one on screen answers. */
        } else if (player_ui_test_active(&run->ui_test)) {
            player_ui_test_open_picker(on_android_file_dialog_callback,
                                       (void *)(uintptr_t)serial, false);
        } else {
            trigger_android_file_picker(run->window, app, serial);
        }
    }
    player_take_android_file_pick(run->next_ui, app);
    if (app->input_files.request_picker) {
        const unsigned serial = player_begin_input_files_pick(app, run->next_ui);
        app->input_files.request_picker = false;
        if (!serial) {
            /* The one on screen answers. */
        } else if (player_ui_test_active(&run->ui_test)) {
            /* The UI test's PICK_FILES answers it, through the same hand-off. */
            player_ui_test_open_picker(on_input_files_dialog_callback, (void *)(uintptr_t)serial,
                                       false);
        } else {
            player_host_show_picker(PLAYER_HOST_PICK_INPUT_FILES, run->window,
                                    player_picker_start(app), on_input_files_dialog_callback,
                                    (void *)(uintptr_t)serial);
        }
    }
    player_take_input_files_pick(app, player_ui_nk_nav_serial(run->next_ui));
    android_file_start_after_add(app);
    android_file_poll(app, player_ui_nk_nav_serial(run->next_ui));
    if (!player_ui_nk_question_open(run->next_ui, app)) android_file_show_failure(app);
    if (app->request_texpack_folder_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->request_texpack_folder_picker = false;
            trigger_texpack_folder_picker(run->window, app);
        }
    }
    player_take_texpack_folder_pick(app);
    if (app->texpack_zip.request_picker) {
        if (!player_ui_test_active(&run->ui_test)) {
            app->texpack_zip.request_picker = false;
            player_host_show_picker(
                PLAYER_HOST_PICK_TEXPACK_ZIP, run->window, player_picker_start(app),
                on_texpack_zip_dialog_callback,
                (void *)(uintptr_t)player_begin_texpack_zip_pick(app, run->next_ui));
        } else {
            /* The UI test's PICK_FILE answers it, through the same hand-off. */
            static unsigned s_test_texpack_zip_serial;
            if (!s_test_texpack_zip_serial) {
                s_test_texpack_zip_serial = player_begin_texpack_zip_pick(app, run->next_ui);
            }
            if (player_ui_test_answer_picker(on_texpack_zip_dialog_callback,
                                             (void *)(uintptr_t)s_test_texpack_zip_serial)) {
                app->texpack_zip.request_picker = false;
                s_test_texpack_zip_serial = 0u;
            }
        }
    }
    player_take_texpack_zip_pick(run->next_ui, app);
    texpack_zip_poll(app);
    player_follow_go_offline(run);
    player_local_network_tick(run);
    if (app->request_open_folder) {
        app->request_open_folder = false;
        if (app->requested_open_path[0] &&
            !player_host_open_folder(app->requested_open_path)) {
            fprintf(stderr, "[PLAYER] The folder could not be opened: %s\n",
                    SDL_GetError());
            player_app_set_folder_open_error(app, app->requested_open_path,
                                             SDL_GetError());
        }
    }

    /* Step 3 requests one worker; progress and completion return through
       SDL user events, so the UI thread never polls a job or performs ISO
       I/O. */
    if (player_app_wizard_take_extraction_request(app)) {
        start_staging_job(app, &run->staging_job);
        if (!run->staging_job) {
            player_package_status_queue_game(
                app, app->selected_game_index, true,
                run->package_status_requested,
                run->package_status_force_requested);
        }
    }
    if (run->staging_job && app->wizard.is_extracting &&
        player_app_wizard_cancel_requested(app)) {
        request_staging_cancel(run->staging_job);
    }
    /* A picked PSN package converts on its own worker; the wizard's cancel
       reaches it the same way. A completion whose event was lost is
       finished here. */
    if (player_app_psn_conversion_take_request(app)) {
        start_psn_job(app, &run->psn_job);
    }
    if (run->psn_job && app->psn_conversion_active &&
        player_app_wizard_cancel_requested(app)) {
        request_psn_cancel(run->psn_job);
    }
    if (psn_job_finished(run->psn_job)) {
        finish_psn_job(app, run->psn_job);
    }
    /* A staging completion whose event SDL refused (a full queue) is finished here,
       as its COMPLETE event finishes it; otherwise the wizard stayed extracting. */
    if (app->active_view != VIEW_ERROR && staging_job_finished(run->staging_job)) {
        sync_staging_progress(app, run->staging_job);
        finish_staging_job(app, run->staging_job);
        player_package_status_queue_game(
            app, app->selected_game_index, true,
            run->package_status_requested,
            run->package_status_force_requested);
    }
    /* Each added image is hashed once, on its own worker: the library's
       Cancel reaches it here, a completion whose event was lost is
       finished here, and the next image waiting starts. */
    if (run->disc_check_job && app->disc_check.cancel_requested) {
        request_disc_check_cancel(run->disc_check_job);
    }
    finish_disc_check_job(app, &run->disc_check_job);
    /* A pressed Factory reset waits for the short jobs to end (player_factory_reset_settling):
       until it is settled no new one starts here, nor below. */
    if (!player_app_factory_reset_asked(app)) start_disc_check_job(app, &run->disc_check_job);

    if (app->request_cover_art_refresh) {
        /* Refresh never waits on this thread: it cancels the running batch and starts over
           with every cover, on the first frame where the disc-art worker has no cover file
           open (Windows refuses to replace an open file). The covers there stay shown. */
        player_cover_art_retire(&run->cover_art);
        if (!player_ui_nk_cover_art_reading(run->next_ui)) {
            app->request_cover_art_refresh = false;
            player_app_refresh_cover_art(app);
        }
    }
    if (!app->request_cover_art_refresh && !player_app_factory_reset_asked(app)) {
        player_cover_art_tick(app, &run->cover_art, run->next_ui);
    } else {
        player_cover_art_reap(&run->cover_art);
    }

    if (app->selected_game_index != run->last_package_selection) {
        run->last_package_selection = app->selected_game_index;
        player_package_status_queue_game(
            app, app->selected_game_index, false,
                run->package_status_requested, run->package_status_force_requested);
    }
    if (app->runtime_package_cache_generation !=
        run->last_package_cache_generation) {
        player_app_package_status_requests_rebuild(
            app, !player_ui_test_take_cache_rescan_deferral(),
            run->package_status_job ? run->package_status_job->build_session_generation : 0,
            SDL_GetTicks(), run->package_status_requested,
            run->package_status_force_requested);
        run->last_package_cache_generation =
            app->runtime_package_cache_generation;
    }
    /* The periodic re-check waits for 2 s with no check running. Counted from
       the previous rescan instead, a check that took 2 s or more (a large
       package, a loaded host) found the next one already queued when it ended,
       so the launcher re-checked back to back and never went idle. When a check
       finishes between frames, its completion also resets last_package_scan_tick
       so slow frames still give the launcher 2 s of quiet before a new round. */
    uint64_t package_scan_now = SDL_GetTicks();
    if (run->package_status_job) {
        run->last_package_scan_tick = package_scan_now;
    } else if (package_scan_now - run->last_package_scan_tick >= 2000) {
        run->package_status_round++;
        player_package_status_queue_all(
            app, run->package_status_requested,
            run->package_status_force_requested);
        run->last_package_scan_tick = package_scan_now;
    }
    /* The build queue goes on behind an open card, and so does its own download; what it has to say
       waits behind the card (player_app_defer_background_result). */
    if (app->active_view != VIEW_ERROR || app->prerequisites.from_queue)
        player_update_prerequisite_operation(app);
    player_unpack_poll(app);
    if (!player_app_removal_running(app) && player_app_prereq_take_resume(app)) {
        /* By the title's identity, not its index: the library may have changed during
           the download. On a refusal the card that says why is already open. */
        const bool card_open = app->active_view == VIEW_ERROR;
        ErrorState open_card;
        if (card_open) open_card = app->last_error;
        (void)player_app_prereq_resume_build(app);
        if (card_open) player_app_defer_background_result(app, &open_card);
    }

    bool build_check_identity_changed = run->build_check_pending &&
        (!run->build_check_disc_id[0] ||
         !app->build_session.disc_id[0] ||
         strcmp(run->build_check_disc_id, app->build_session.disc_id) != 0 ||
         run->build_check_session_generation == 0 ||
         app->build_session.session_generation !=
             run->build_check_session_generation);
    if (build_check_identity_changed) {
        /* Only a different build session or title releases the latch;
           cache epochs describe status identity, not build identity. */
        run->build_check_pending = false;
        run->build_check_disc_id[0] = '\0';
        run->build_check_session_generation = 0;
        run->build_check_cache_generation = 0;
    }
    /* Poll every loop so the child keeps progressing when another view is
       visible. Completion is keyed to the build session's disc, not the
       current library selection. */
    player_app_poll_package_build(app, SDL_GetTicks());
    player_build_host_tick(run);
    player_storage_tick(app, &run->storage);
    int build_game_index;
    /* nk_cli.py reports the package PASS before it has finished writing, so the
       build counts as done only once its child has exited cleanly. A finished
       tools download leaves the session complete too; that is the prerequisite
       card's, not a package build's. */
    if (player_app_build_session_is_android_export(app)) {
        /* A build for Android (#3956): its package is the export, never this device's, so there
           is no package check and no Play; the dialog shows where it is, once per session. */
        (void)player_app_apply_android_export_outcome(app);
    } else if (!run->build_check_pending &&
               player_app_take_build_check(app, run->build_check_disc_id,
                                           &run->build_check_session_generation,
                                           &build_game_index)) {
        if (build_game_index >= 0 && build_game_index < app->game_count) {
            run->build_check_cache_generation =
                app->runtime_package_cache_generation;
            run->build_check_pending = true;
            player_package_status_queue_game(
                app, build_game_index, true,
                run->package_status_requested,
                run->package_status_force_requested);
        } else {
            run->build_check_cache_generation = 0;
            /* The queue's own build: the queue step below retires it (#4485). */
            if (!player_app_rebuild_queue_owns_build(app)) {
                const bool card_open = app->active_view == VIEW_ERROR;
                ErrorState open_card;
                if (card_open) open_card = app->last_error;
                player_app_set_build_error(
                    app, "package",
                    "Package completed without its library title.",
                    app->build_session.log_file_path);
                if (card_open) player_app_defer_background_result(app, &open_card);
            }
        }
    } else {
        /* Once per session, like the completion branch above (#1277). */
        (void)player_app_apply_build_outcome(app);
    }
    /* Rebuild all: the next title starts once nothing else is building,
       and which games an older Nakagawa built is read again when asked. */
    player_app_rebuild_queue_step(app);
    player_build_disc_tick(app, &run->build_disc_job);
    player_app_update_build_awake(app);
    run->outdated_scan_job = player_outdated_scan_poll(app, run->outdated_scan_job, false);
    run->disc_list_job = player_disc_list_poll(app, run->disc_list_job, false);

    if (!player_app_factory_reset_asked(app)) {
        (void)player_package_status_start_next(
            app, run->next_ui, &run->package_status_job, run->package_status_requested,
            run->package_status_force_requested, run->build_check_disc_id,
            run->build_check_session_generation, run->build_check_cache_generation,
            &run->build_check_pending, run->package_status_round);
    }
    player_ui_opening(run->next_ui)->loading = run->package_status_job != NULL;
    if (run->package_status_job) {
        player_ui_test_catalog_drive(&run->package_status_job->catalog_test);
    }
}

/* The longest clock step one frame gives the stick calibration: a stalled frame (a window
   drag, a slow disk) must not end its timed rest sampling at once. */
#define PLAYER_CALIBRATION_MAX_STEP_MS 100u

/* B held on the Controls page's buttons goes back, as Esc does. */
static void player_frame_controls_back(PlayerRun *run) {
    if (!player_controls_buttons_shown(&run->app)) s_pad_back_hold.down = false;
    if (nk_pad_hold_due(&s_pad_back_hold, run->gamepad ? SDL_GetGamepadID(run->gamepad) : 0,
                        SDL_GetTicks())) {
        player_go_back(&run->app, run->window, &run->running, false);
    }
}

/* Calibrate starts a calibration on the pad in use as it is chosen. The sampling reads that
   pad until the calibration ends, though a press of another pad, even in the next event
   batch, makes that pad the one in use (#4980). */
static void player_calibration_bind(PlayerRun *run, const PlayerApp *app) {
    if (run == NULL) return;
    run->calibration_pad = run->gamepad && input_settings_is_calibrating(&app->input_settings)
        ? SDL_GetGamepadID(run->gamepad) : 0;
}

/* A copied file changed after the page was laid out (player_ui_nk_inbox_changed). */
static bool player_run_inbox_changed(const PlayerRun *run) {
    return run != NULL && player_ui_nk_inbox_changed(run->next_ui);
}

/* The running game and the window handoff to it, and the controller's live input. */
static void player_frame_game_session(PlayerRun *run) {
    PlayerApp *app = &run->app;
    /* The launcher music follows the launch: a starting game fades it out, and
       the worker below waits until it has let go of the audio device (#2207). */
    player_ui_nk_update_music(run->next_ui, app);
    player_ui_nk_update_inbox(run->next_ui, app);
    player_ui_nk_update_saves_job(run->next_ui, app);
    player_ui_nk_update_saves_look(run->next_ui, app);
    if (s_move.thread && SDL_GetAtomicInt(&s_move.done)) {
        SDL_WaitThread(s_move.thread, NULL);
        s_move.thread = NULL;
        if (app->move.open) app->move = s_move.page;
        player_ui_nk_request_present(run->next_ui);
    }
    if (!s_move.thread) player_ui_nk_update_older_saves(run->next_ui, app);
    /* A launch the worker finished becomes the running game, or its card. */
    run->launch_job = player_launch_job_poll(app, run->launch_job, false,
                                             player_ui_nk_launcher_audio_closed(run->next_ui),
                                             run);

    player_removal_poll(run);

    if (!player_ui_test_game_faked(&run->ui_test))
        (void)player_app_poll_game_session(app, SDL_GetTicks());
    if (!app->is_game_running && !app->launch_pending &&
        (run->guest_memory_channel_active || run->guest_memory_channel.view)) {
        player_achievements_stop_channel(run);
    }
    player_app_achievements_start_over(app);
    /* Discord status (#2259), when the user turned it on: shows the running game and
       clears it once the game has exited. Never waits; quiet when Discord is not running. */
    player_app_discord_tick(app, SDL_GetTicks());
    /* The launcher stays open behind the game (#1298): minimizing it
       unasked surprised users. When the game ends, it comes back to the
       front, and a later launch gets its own handoff. */
    if (run->interactive_window && run->launcher_handoff_attempted &&
        !app->is_game_running) {
        SDL_RaiseWindow(run->window);
        run->launcher_handoff_attempted = false;
    }
    /* The game reports its window through the boot-event marker; the
       launcher, still the foreground process because it kept drawing,
       then hands that window the foreground once. The runtime asks for it
       as well, with the permission AllowSetForegroundWindow gave its
       process at spawn. Missing evidence keeps the launcher in front. */
    bool child_window_ready = app->is_game_running &&
        app->launch_session.boot_event_file_path[0] &&
        player_app_child_window_ready(app);
    if (player_app_should_attempt_window_handoff(
            run->interactive_window, app->is_game_running,
            run->launcher_handoff_attempted, child_window_ready)) {
        run->launcher_handoff_attempted = true;
        bool fronted = nk_platform_bring_process_window_to_front(
            &app->launch_session.process);
        /* No POSIX backend raises another process's window: X11 and Wayland
           leave focus to the window manager, which gives the new game
           window focus itself. The raise always reports false there, and
           the stall path below minimizes instead of raising. */
        if (!fronted && nk_platform_can_front_process_windows()) {
            fprintf(stderr, "[PLAYER] The game window could not be brought to the front; "
                            "it stays where Windows put it.\n");
        }
    }
    /* A stalled game keeps running, so its window would otherwise cover
       the launcher and hide the only actionable notice. Raise the player
       once when the notice first appears. When the notice is dismissed or
       a frame resumes, return focus to the game; on platforms without a
       process-window raise, minimize only after that explicit notice
       transition so the previous game window can be seen again. */
    if (app->stalled_game_notice_raise_requested) {
        app->stalled_game_notice_raise_requested = false;
        if (run->interactive_window) SDL_RaiseWindow(run->window);
    }
    if (app->stalled_game_restore_game_front_requested) {
        app->stalled_game_restore_game_front_requested = false;
        if (run->interactive_window && app->is_game_running &&
            !nk_platform_bring_process_window_to_front(
                &app->launch_session.process)) {
            SDL_MinimizeWindow(run->window);
        }
    }
    if (run->interactive_window) {
        player_apply_launcher_fullscreen(app, run->window,
                                         &run->applied_launcher_fullscreen);
    }

    player_frame_controls_back(run);
    player_frame_pad_setup(run);

    /* Live input sampling for controller settings monitor (#357). A guided calibration reads
       only the pad Calibrate recorded (player_calibration_bind), though another pad's press
       or move makes that pad the one in use: its rest and extremes come from one stick
       (#4980). If that pad goes, the calibration is cancelled rather than finished on
       another. */
    SDL_Gamepad *sampled = run->gamepad;
    if (!input_settings_is_calibrating(&app->input_settings)) {
        run->calibration_pad = 0;
    } else {
        sampled = run->calibration_pad ? SDL_GetGamepadFromID(run->calibration_pad) : NULL;
        if (run->calibration_pad && !sampled) {
            input_settings_cancel_calibration(&app->input_settings);
            run->calibration_pad = 0;
            printf("[PLAYER] Calibration cancelled: its controller was disconnected\n");
        }
    }
    if (sampled) {
        for (int b = 0; b < NK_HOST_BUTTON_COUNT; b++) {
            app->host_buttons_live[b] = SDL_GetGamepadButton(sampled, (SDL_GamepadButton)b);
        }
        for (int a = 0; a < NK_HOST_AXIS_COUNT; a++) {
            app->host_axes_live[a] = SDL_GetGamepadAxis(sampled, (SDL_GamepadAxis)a);
        }
    } else {
        memset(app->host_buttons_live, 0, sizeof(app->host_buttons_live));
        memset(app->host_axes_live, 0, sizeof(app->host_axes_live));
    }

    /* Guided analog calibration (#357), while its page is shown, on the frame's own clock
       step: time spent on another view (F12's developer log) never arrives as one long
       step that ends the rest sampling at once, and a stalled frame counts as at most
       PLAYER_CALIBRATION_MAX_STEP_MS. */
    if (app->active_view == VIEW_CONTROLLER_SETTINGS &&
        input_settings_is_calibrating(&app->input_settings)) {
        uint32_t dt_ms = run->frame_delta_ms < PLAYER_CALIBRATION_MAX_STEP_MS
            ? run->frame_delta_ms : PLAYER_CALIBRATION_MAX_STEP_MS;
        input_settings_update_calibration(&app->input_settings, (int)dt_ms,
                                          app->host_axes_live);
    }
}

/* Clear shared library cache: the measurement of that folder ends first. It stops within an
   entry or two; a drive that does not answer holds the launcher for a second at most. */
static void player_run_stop_storage(PlayerRun *run) {
    (void)player_storage_stop(&run->app, &run->storage, 1000u);
}

/* Whether a job that can take minutes works in the folders a factory reset moves: the reset
   does not wait for it. A finished staging or PSN job stays allocated until the next one. */
static bool player_factory_reset_busy(const PlayerRun *run) {
    return run->app.collection.work || run->app.collection.ended || run->launch_job || run->removal_job || run->app.saves_job.running ||
           s_update_job || run->disc_check_job ||
           s_report_job || s_unpack_job || s_cheat_db_job || s_content_import || s_import_discard ||
           s_android_file ||
           (s_texpack_zip && SDL_GetAtomicInt(&s_texpack_zip->state) != CONTENT_IMPORT_DONE) ||
           s_android_file || run->app.android_file.busy ||
           run->app.save_copy.state != PLAYER_SAVE_COPY_IDLE ||
           (run->staging_job && !run->staging_job->completion_handled) ||
           (run->psn_job && !run->psn_job->completion_handled);
}

/* Whether a short job still reads or writes in those folders; the ones that can be are
   cancelled. Asked each frame until none is left. The news and the server list workers are not
   here: they open no file in those folders. The launcher music's file is the program's own. */
static bool player_factory_reset_settling(PlayerRun *run) {
    bool settling = !player_storage_stop(&run->app, &run->storage, 0u);
    /* Cancelled, never joined here; a batch that reads the disc list or still writes its last
       PNG holds the cache mutex, and the reset waits for it like any worker. */
    player_cover_art_retire(&run->cover_art);
    if (player_cover_art_try_lock_cache(&run->cover_art)) {
        player_cover_art_unlock_cache(&run->cover_art);
    } else {
        settling = true;
    }
    /* The package checks end by themselves, as the reads for the library's pictures do. */
    return settling || run->package_status_job || run->outdated_scan_job || run->build_disc_job ||
           player_ui_nk_reading_files(run->next_ui);
}

/* Draws the frame, then takes the requests the draw made. A launcher no one can see draws
   nothing (player_run_pace, #3740); the requests an event made are still taken. A frame that
   shows what the window already shows is laid out but not presented (#4027); the first one
   after a pass that drew nothing is. */
static void player_frame_render(PlayerRun *run) {
    PlayerApp *app = &run->app;
    player_ui_test_begin_frame(&run->ui_test, run->window, app);
    if (run->expose_action_pending) {
        run->expose_action_pending = false;
        player_apply_expose_action(run);
    }
    if (player_run_pace(run, 0u).draw && !player_ui_test_window_undrawn(&run->ui_test)) {
        const bool acts = player_frame_acts(run->next_ui);
        player_render_active_ui(run, run->next_ui, app, run->renderer, run->window);
        player_note_seen(app, run->next_ui, acts);
    } else {
        /* Nothing shows what a press would do now, so none is kept for the frame after the window
           is back. */
        player_ui_nk_drop_input(run->next_ui);
        player_ui_nk_request_present(run->next_ui);
    }
    if (run->removal_result_undrawn) {
        run->removal_result_undrawn = false;
        s_press_from_ns = SDL_GetTicksNS();
    }
    /* Consume renderer requests in the same frame that created them. A
       later event batch may change the selected title before the next
       loop iteration, which must not redirect this retry. */
    PlayerOnlineStartStep online_step = player_app_online_start_step(app, SDL_GetTicks());
    if (online_step == PLAYER_ONLINE_START_ASK_GITHUB) {
        app->update.from_launch = true;
        player_update_start(app, PLAYER_UPDATE_JOB_CHECK);
    }
    int launch_index = online_step == PLAYER_ONLINE_START_GO
        ? player_app_take_launch_request(app, run->launch_job != NULL) : -1;
    if (launch_index >= 0) {
        player_note_launcher_display(app, run->window);
        /* The start takes the stick's lock and may move saves: the check for older saves gives
           way, and the launch worker looks in this game's old folder itself (#5919). */
        player_ui_nk_stop_older_saves(run->next_ui);
        run->launch_job = player_launch_job_start(
            app, launch_index, player_ui_nk_launcher_audio_closed(run->next_ui), run);
        /* The inline fallback can fail before launch_begin takes the choices. */
        player_app_discard_launch_request(app);
    }
    if (player_app_factory_reset_asked(app)) {
        /* Read before the step, which takes the request. */
        const bool deletes = app->request_factory_delete;
        player_ui_nk_stop_older_saves(run->next_ui); /* it reads in the folders that move */
        /* The badge pictures' lock is held over the move: an achievements request on its way
           then neither reads nor writes one, and the new epoch drops what it wanted to keep. */
        SDL_Mutex *badges = run->ach_badge_cache_lock;
        const bool badges_held = !badges || SDL_TryLockMutex(badges);
        const bool busy = s_move.thread || player_factory_reset_busy(run);
        const bool settling = !busy && (player_factory_reset_settling(run) || !badges_held);
        if (player_app_factory_reset_step(app, busy, settling, SDL_GetTicks()) ==
            PLAYER_FACTORY_RESET_GO) {
            SDL_AddAtomicInt(&run->ach_badge_cache_epoch, 1);
            char stamp[32];
            time_t now = time(NULL);
            struct tm *local = localtime(&now);
            if (!local || strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", local) == 0) {
                snprintf(stamp, sizeof(stamp), "%lld", (long long)now);
            }
            content_import_forget_waiting();
            const bool reset = deletes
                ? player_app_factory_delete(app, stamp, app->factory_delete_extra)
                : player_app_factory_reset(app, stamp);
            if (reset && app->factory_reset_leftover[0] && run->interactive_window &&
                !app->launch_headless && !player_ui_test_active(&run->ui_test)) {
                char left[sizeof(app->factory_reset_leftover) + 256];
                snprintf(left, sizeof(left), NK_UI_STR(ERROR_FACTORY_DELETE_LEFTOVER_FORMAT),
                         app->factory_reset_leftover);
                player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING, "Factory reset", left,
                                                    run->window);
            }
            if (reset && nk_platform_credential_store_available() &&
                !player_ach_credential_delete()) {
                const char *message = "Your RetroAchievements sign-in token could not be removed.";
                fprintf(stderr, "[PLAYER] Factory reset: %s\n", message);
                if (run->interactive_window && !app->launch_headless &&
                    !player_ui_test_active(&run->ui_test)) {
                    player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING,
                                                        "Factory reset", message, run->window);
                }
            }
            /* The user's SteamGridDB key goes with the settings (#2810). */
            if (app->factory_reset_done && !player_steam_art_forget_key(run)) {
                const char *kept = NK_UI_STR(SETTINGS_STEAM_ART_KEY_NOT_REMOVED);
                fprintf(stderr, "[PLAYER] Factory reset: %s\n", kept);
                if (run->interactive_window && !app->launch_headless &&
                    !player_ui_test_active(&run->ui_test)) {
                    player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING, "Factory reset",
                                                        kept, run->window);
                }
            }
        }
        if (badges && badges_held) SDL_UnlockMutex(badges);
    }
    if (app->request_package_status_retry) {
        app->request_package_status_retry = false;
        player_app_runtime_package_cache_mark_explicit_retry(
            app, app->selected_game_index);
        player_package_status_queue_game(
            app, app->selected_game_index, true,
            run->package_status_requested, run->package_status_force_requested);
    }
    if (run->interactive_window) {
        player_apply_launcher_fullscreen(app, run->window,
                                         &run->applied_launcher_fullscreen);
    }
    player_ui_test_end_frame(&run->ui_test, app, run->renderer, run->running, k_invalid_disc_message);
}

/* Stops the jobs and the game, saves, and tears the window down; the exit code. */
static int player_shutdown(PlayerRun *run) {
    PlayerApp *app = &run->app;
    player_collection_shutdown(app);
    player_app_discovery_stop(app);
    player_app_discard_launch_request(app);
    SDL_RemoveEventWatch(player_window_expose_watch, run);
    /* A binding made in the same moment as the quit is written before closing; a
       write that fails now has nowhere left to be shown, so it goes to the log. */
    if (input_settings_flush(&app->input_settings) != NK_OK) {
        fprintf(stderr, "[PLAYER] Controls not saved: %s\n",
                app->input_settings.save_diagnostic);
    }

    /* Closing: a package check still hashing stops at its next read, so the
       window does not hang until every startup check is done. */
    SDL_SetAtomicInt(&s_player_closing, 1);
    nk_platform_end_move_waits(true);
    player_ui_test_package_gate_release();
    player_ui_nk_stop_older_saves(run->next_ui);
    run->outdated_scan_job = player_outdated_scan_poll(app, run->outdated_scan_job, true);
    run->disc_list_job = player_disc_list_poll(app, run->disc_list_job, true);

    if (s_move.thread) {
        SDL_WaitThread(s_move.thread, NULL);
        s_move.thread = NULL;
    }
    player_removal_shutdown(run);
    if (!player_ui_nk_close_saves_job(run->next_ui, app, PLAYER_CLOSE_WORKER_WAIT_MS)) {
        fprintf(stderr, "[PLAYER] Closing without waiting for the copy of the saves. The Saves "
                        "page shows whether it was finished.\n");
        fflush(stderr);
    }
    /* A launch still on its worker finishes first, so its game is stopped. */
    run->launch_job = player_launch_job_poll(app, run->launch_job, true,
                                             player_ui_nk_launcher_audio_closed(run->next_ui),
                                             run);
    if (app->is_game_running) {
        player_app_stop_game(app);
        /* Bounded: a program that does not end never holds the launcher open. On the POSIX
           desktop it keeps the stick's lock itself, so a new launcher still finds it in use. */
        if (player_app_game_stopping(app)) {
            /* Nobody reads its output from here on: the file is closed with what arrived, of a
               long run its first and latest parts (#3750). */
            nk_launch_output_finish(&app->launch_session, NULL, NULL, 0u, NULL);
            fprintf(stderr, "[PLAYER] Closing: the game has not ended yet; its output stays "
                            "in %s\n", app->boot_event_file_path);
        }
    }
    player_achievements_shutdown(run);

    /* After a factory reset nothing is saved: the settings would bring the
       config folder back. */
    if (run->interactive_window && !app->factory_reset_done) {
        player_capture_window_settings(app, run->window);
        /* The window is going, so only the log can say it now. */
        (void)player_app_persist_settings(app);
        if (app->settings_save_failed) {
            fprintf(stderr, "[PLAYER] The settings could not be saved at exit.\n");
        }
    }
    /* By its handle, not only the flag: a new consent card clears the flag while a
       worker it no longer polls may still be running. */
    if (app->prerequisite_job_started || app->bootstrap_session.thread_handle) {
        package_builder_bootstrap_python_cancel(&app->bootstrap_session);
        package_builder_bootstrap_python_close(&app->bootstrap_session);
        app->prerequisite_job_started = false;
    }
    if (app->prerequisite_fetcher_started) {
        package_builder_stop_prerequisite_fetch(&app->build_session);
        app->prerequisite_fetcher_started = false;
    }
    /* A package build still running stops before the player goes. Left alone
       it outlived the window and kept writing into the user's data folder: on
       Windows the build's job object ended it as the player exited, but
       elsewhere it ran on as an orphan. Cancel ends the whole build process
       tree and waits for it, the same as Cancel on the build screen. */
    if (app->build_session.is_building) {
        player_app_cancel_package_build(app);
        fprintf(stderr, "[PLAYER] Closing: the package build was stopped.\n");
    }
    /* The host's service ends with the build (#5103), and so does the wake request (#5855). */
    player_build_host_tick(run);
    player_app_end_build_awake(app);

    player_app_stop_review(app);
    player_update_shutdown();
    player_news_shutdown(app);
    player_online_play_list_shutdown();
    player_counts_shutdown(app);
    player_cheat_db_shutdown();
    player_online_check_shutdown();
    player_report_shutdown();
    player_unpack_shutdown();
    player_app_close_license_document(app);
    player_app_discord_shutdown(app);
    destroy_staging_job(&run->staging_job);
    destroy_psn_job(&run->psn_job);
    content_import_shutdown(app);
    android_file_shutdown();
    texpack_zip_shutdown();
    player_release_save_folder(run->next_ui);
    player_poll_save_copy(run->next_ui, app, false);
    destroy_build_disc_job(&run->build_disc_job);
    player_app_finish_content_import(app, false);
    content_import_discard_shutdown(app);
    destroy_disc_check_job(&run->disc_check_job);
    if (app->disc_check.queue != app->disc_check.first) free(app->disc_check.queue);
    if (app->drop_paths != app->first_drop) free(app->drop_paths);
    /* Closing waits for the measurement to end, and frees the reset question's folders. */
    if (run->storage.thread) {
        SDL_SetAtomicInt(&run->storage.cancel, 1);
        SDL_WaitThread(run->storage.thread, NULL);
        run->storage.thread = NULL;
    }
    player_factory_delete_plan_free(run->storage.plan);
    run->storage.plan = NULL;
    player_cover_art_shutdown(&run->cover_art);
    player_steam_art_shutdown(app, &run->steam_art_job);
    nk_secure_zero(run->steam_art_key, sizeof(run->steam_art_key));
    if (run->package_status_job) {
        if (run->package_status_job->thread) {
            SDL_WaitThread(run->package_status_job->thread, NULL);
            run->package_status_job->thread = NULL;
        }
        player_ui_test_catalog_release(&run->package_status_job->catalog_test);
        free(run->package_status_job);
        run->package_status_job = NULL;
    }
    player_ui_test_package_gate_destroy();

    player_pad_close_all(run);
    player_host_close_controllers();
    player_pad_setup_close(run);
    player_ui_test_destroy_target(&run->ui_test, run->renderer);
    player_ui_nk_destroy(run->next_ui);
    player_app_free_older_saves(app);
    SDL_DestroyRenderer(run->renderer);
    SDL_DestroyWindow(run->window);
    if (app->factory_reset_done) {
        bool start_copy = run->interactive_window;
        if (player_ui_test_skip_factory_restart(&run->ui_test)) {
            start_copy = false;
        }
        if (start_copy && !player_start_fresh_copy()) {
            fprintf(stderr, "[PLAYER] Factory reset is done, but a new copy of the player could "
                            "not be started (%s). Start it again to set it up.\n", SDL_GetError());
            player_host_show_simple_message_box(SDL_MESSAGEBOX_INFORMATION,
                                                "Factory reset is done",
                                                "Start Nakagawa Recomp again to set it up.",
                                                NULL);
        }
    }
    SDL_Quit();
    if (player_ui_test_active(&run->ui_test) && player_ui_test_failed(&run->ui_test)) return 1;
    return 0;
}

/* The start ended before its first frame: closes Android's early window and names a refused runtime. */
static int player_start_ended(PlayerRun *run, const PlayerCli *cli, bool early, int code) {
    char error[NK_MAX_PATH + 160] = "";
    if (early) {
        player_ui_nk_destroy(run->next_ui);
        SDL_DestroyRenderer(run->renderer);
        SDL_DestroyWindow(run->window);
        SDL_Quit();
    }
    if (!player_app_runtime_refused(&run->app, true, error, sizeof(error))) return code;
    player_start_refused(cli, error);
    return 2;
}

int main(int argc, char *argv[]) {
    /* Windows: a library loaded by name from here on is looked for only in this program's folder
       and System32, not the current folder or PATH. First; reported once the streams exist. */
    const bool library_search_hardened = nk_platform_harden_library_search();
    /* Windows: UTF-8 console output and argv rebuilt from the UTF-16 command line. */
    (void)nk_platform_init_utf8_main(&argc, &argv);
    /* One taskbar group for the launcher, its games and a pinned shortcut (#2006): set before
       any window, SDL's message boxes included. */
    player_host_set_app_identity();

    /* Android: system-log streams and the unpacked-files folder (no-op elsewhere). */
    (void)nk_platform_host_startup("nakagawa");
    player_host_startup("nativeMainStarted");
    /* The command line is checked once, here; the data root and the rest of startup read the
       canonical result. A refusal is printed below, once the output streams exist. */
    PlayerCli cli;
    const bool background_hashes = argc == 1 && !player_host_dialogs_hidden();
    const bool cli_good = player_cli_normalize(&cli, argc, argv);
    char data_root_refusal[NK_MAX_PATH + 160] = "";
    if (cli_good) {
        argc = cli.argc;
        argv = cli.argv;
        if (!player_apply_user_data_root(argc, argv, data_root_refusal,
                                         sizeof(data_root_refusal)) &&
            !data_root_refusal[0]) {
            return 2; /* portable mode, which has said why in its own box */
        }
    }
    /* Compressed disc images: CHD is read through the vendored libchdr. */
    nk_disc_chd_register();
    /* Windows (a GUI-subsystem program): the parent console, or player-output.txt in the
       logs folder, unbuffered (#1303). Nothing to do elsewhere. */
    nk_platform_setup_standard_streams("player-output.txt");
    if (!library_search_hardened) {
        fprintf(stderr, "[PLAYER] Windows refused to limit where DLLs are loaded from "
                        "(SetDefaultDllDirectories); the current folder and PATH may still be "
                        "searched.\n");
    }
    /* A bad argument is refused wherever it stands, --help and --version included; an unknown
       option or a stray argument only beside an unattended option (player_cli_normalize). */
    if (!cli_good) {
        fprintf(stderr, "[PLAYER] %s Run nakagawa_player --help to list the options.\n",
                cli.error);
        return 2;
    }
    if (data_root_refusal[0]) {
        player_start_refused(&cli, data_root_refusal);
        return 2;
    }
    PlayerRuntimeCheck *pending = NULL;
    char runtime_error[NK_MAX_PATH + 160] = "";
    if (nk_platform_host_kind() == NK_HOST_WINDOWS || nk_platform_host_kind() == NK_HOST_LINUX) {
        char exe[NK_MAX_PATH];
        if (!nk_platform_get_executable_path(exe, sizeof(exe))) {
            player_start_refused(&cli, "Nakagawa couldn't find its own folder. Install Nakagawa again.");
            return 2;
        }
        if (!player_check_runtime_manifest(exe, background_hashes ? &pending : NULL,
                                           runtime_error, sizeof(runtime_error))) {
            player_start_refused(&cli, runtime_error);
            return 2;
        }
    }
    if (cli.help || cli.version) {
        if (cli.help) player_cli_print_usage();
        else printf("Nakagawa Recomp %s\n", player_report_version());
        return 0;
    }
    if (cli.ignored_count > 0u) {
        fprintf(stderr, "[PLAYER] Ignoring what this player does not use: %s. Run "
                        "nakagawa_player --help to list the options.\n", cli.ignored);
    }
    player_report_legacy_data_root();

    static PlayerRun run;
    memset(&run, 0, sizeof(run));
    player_app_init_defaults(&run.app);
    player_ui_test_init(&run.ui_test);
    run.launch_index = -1;
    run.override_w = 1280;
    run.override_h = 720;
    run.capture_render_scale = 1.0f;
    run.app.runtime_check = pending;

    /* Take the guard before reading settings, even if the first launcher is about to exit. */
    int code = player_parse_command_line(&run, argc, argv);
    if (code == PLAYER_RUN_CONTINUE) code = player_claim_single_instance(&run, &cli);
    if (code != PLAYER_RUN_CONTINUE) return player_start_ended(&run, &cli, false, code);
    player_app_load_settings(&run.app, NULL);
    /* LauncherActivity passes no arguments. Show the mark before recovery and discovery.
       The library decides whether Welcome follows it. */
    const bool early = argc == 1 && player_ui_nk_host() == NK_HOST_ANDROID;
    if (early) {
        int opened = player_open_window(&run);
        if (opened != PLAYER_RUN_CONTINUE) return opened;
        PlayerOpening *opening = player_ui_opening(run.next_ui);
        run.app.nickname_prompt_held = true;
        opening->start = opening->loading = true;
        player_render_active_ui(&run, run.next_ui, &run.app, run.renderer, run.window);
    }
    player_run_init(&run);
    code = player_load_library(&run);
    if (code == PLAYER_RUN_CONTINUE) {
        /* A screenshot and a UI test show the list in their first frame. */
        const bool list_first = run.screenshot_path || run.test_view ||
                                player_ui_test_active(&run.ui_test);
        if (list_first) player_app_disc_list_load(&run.app);
        player_apply_test_view(&run.app, run.test_view);
        player_ui_test_prepare_app(&run.ui_test, &run.app);
        player_ui_test_apply_motion(&run.ui_test, &run.app);
        /* The setup asks for the nickname; over the library only its own test view does. The
           question about newer versions is there for a player whom the setup has not asked. */
        const bool first_start =
            run.test_view != NULL && strcmp(run.test_view, "first-start") == 0;
        const bool named_page = run.screenshot_path != NULL || run.test_view != NULL ||
                                player_ui_test_active(&run.ui_test);
        run.app.nickname_prompt_held = !run.test_view || strcmp(run.test_view, "nickname-prompt") != 0;
        run.app.update_question_held =
            (!first_start && (named_page || run.app.launch_headless ||
                              player_host_dialogs_hidden())) ||
            !nk_update_check_supported() ||
            (PLAYER_UI_TEST_BUILD && getenv("NK_UI_TEST_NO_UPDATE_CHECK") != NULL);
        if (!early) {
            run.app.window_width = run.override_w;
            run.app.window_height = run.override_h;
        }
        player_cli_notice(&cli, run.app.cli_notice, sizeof(run.app.cli_notice));
        code = player_command_line_launch(&run);
    }
    if (code == PLAYER_RUN_CONTINUE && !early) code = player_open_window(&run);
    if (code == PLAYER_RUN_CONTINUE) {
        PlayerOpening *opening = player_ui_opening(run.next_ui);
        PlayerOpening start = player_ui_start(
            run.launch_now || run.launch_title || run.launch_index_requested || run.app.is_game_running ||
                run.initial_iso_path || run.deferred_pick_path[0],
            run.test_view || run.screenshot_path || player_ui_test_active(&run.ui_test),
            run.interactive_window && !run.app.launch_headless, run.user_library_count > 0,
            run.app.settings_found || run.app.settings.welcome_done,
            run.app.settings.nickname_asked || strcmp(run.app.settings.nickname, NK_NICKNAME_DEFAULT));
        if (early && player_ui_nk_last_presented(run.next_ui)) opening->welcome = start.welcome;
        else *opening = start;
        if (PLAYER_UI_TEST_BUILD && run.test_view && !strcmp(run.test_view, "first-start") &&
            getenv("NK_UI_TEST_START_PICTURE"))
            opening->start = true;
        if (run.test_view && !strcmp(run.test_view, "first-start") && !run.app.settings.nickname_asked &&
            !run.app.settings.welcome_done)
            opening->welcome = true;
    }
    if (code == PLAYER_RUN_CONTINUE) code = player_capture_screenshot(&run);
    if (code != PLAYER_RUN_CONTINUE) code = player_start_ended(&run, &cli, early, code);
    if (code != PLAYER_RUN_CONTINUE) {
        nk_disc_dat_free(&run.app.disc_list);
        nk_platform_single_instance_release(&run.instance);
        return code;
    }

    run.offline_seen = nk_offline();
    /* Native UI regressions and named screenshot views stay offline. In an ordinary interactive
       run, only the persisted, user-approved switch may start the RA client. */
    if (run.interactive_window && run.screenshot_path == NULL && run.test_view == NULL &&
        !player_ui_test_active(&run.ui_test)) {
        player_update_clean_up(&run.app);
        player_achievements_start(&run);
        if (run.app.settings.steam_artwork) player_steam_art_load_key(&run);
    }

    if (!run.app.disc_list_loaded) run.disc_list_job = player_disc_list_start(&run.app);
    player_loop_start(&run);
    /* Removed in player_shutdown, before the window and its UI are destroyed. */
    SDL_AddEventWatch(player_window_expose_watch, &run);
    if (run.deferred_pick_path[0]) {
        if (player_path_is_pbp_package(run.deferred_pick_path)) {
            player_take_picked_package(&run.app, run.deferred_pick_path);
        } else {
            player_take_picked_compressed(&run.app, run.deferred_pick_path);
        }
    }
    while (run.running && !run.app.should_quit) {
        if (player_app_runtime_refused(&run.app, false, runtime_error, sizeof(runtime_error))) break;
        player_frame_begin(&run);
        player_frame_events(&run);
        player_frame_requests(&run);
        player_frame_game_session(&run);
        player_frame_render(&run);
    }
    /* Closing the window during the check still joins the worker and reports a bad file. */
    if (run.app.runtime_check)
        player_app_runtime_refused(&run.app, true, runtime_error, sizeof(runtime_error));
    if (runtime_error[0]) player_start_refused(&cli, runtime_error);
    code = player_shutdown(&run);
    nk_disc_dat_free(&run.app.disc_list);
    nk_platform_single_instance_release(&run.instance);
    return runtime_error[0] ? 2 : code;
}
