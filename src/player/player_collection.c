/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "player_state.h"
#include "iso_reader.h"
#include "../ui/nk_ui_text.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct Path {
    struct Path *next;
    char name[];
} Path;

typedef struct Result {
    PlayerCollectionRow row;
    struct Result *next;
} Result;

/* Only the worker reads the file system. It publishes whole rows. Once Add
   starts the worker owns the rows until the single library write finishes. */
struct PlayerCollectionWork {
    PlayerCollectionWork *next; /* in PlayerCollection.ended */
    NkThread *thread;
    atomic_bool cancel, done;
    _Atomic(Result *) pending;
    Result *ready; /* owned by the UI, in discovery order */
    Path *paths;
    const char *folder;
    char again[NK_MAX_PATH];
    PlayerDocumentWalk documents;
    bool multiple;
    bool failed;
    NkLibrary *library;
    PlayerCollection *saving;
    bool setup;
    uint64_t saved[3]; /* the library file as this worker left it */
    char root[NK_MAX_PATH];
};

static bool stopped(PlayerCollectionWork *work) {
    return work->failed || atomic_load(&work->cancel);
}

static bool publish(PlayerCollectionWork *work, const char *path, const char *name,
                    const char *reason) {
    if (stopped(work)) return false;
    Result *result = calloc(1, sizeof(*result));
    if (!result) {
        work->failed = true;
        return false;
    }
    GameRecord *game = &result->row.game;
    if (path && strlen(path) < sizeof(game->iso_path)) strcpy(game->iso_path, path);
    else if (!reason) {
        reason = NK_UI_STR(COLLECTION_LONG);
        if (!name) name = player_path_base_name(path);
    }
    if (name) nk_shared_text_copy(game->document_name, sizeof(game->document_name), name,
                                  NK_SHARED_TEXT_COPY_TRUNCATE);
    result->row.reason = reason ? reason : iso_preview_game(game);
    result->next = atomic_load(&work->pending);
    while (!atomic_compare_exchange_weak(&work->pending, &result->next, result)) {}
    return !stopped(work);
}

static bool document(void *ctx, const char *path, const char *name) {
    if (!name) return !stopped(ctx);
    return publish(ctx, path, name, path ? NULL : NK_UI_STR(COLLECTION_UNREAD));
}

static bool push(PlayerCollectionWork *work, const char *name) {
    Path *path = malloc(sizeof(*path) + strlen(name) + 1);
    if (!path) {
        work->failed = true;
        return false;
    }
    strcpy(path->name, name);
    path->next = work->paths;
    work->paths = path;
    return true;
}

bool player_collection_candidate(const char *name) {
    const char *ext = name ? strrchr(name, '.') : NULL;
    if (!ext || strlen(ext) != 4) return false;
    char lower[] = {(char)(ext[1] | 32), (char)(ext[2] | 32), (char)(ext[3] | 32), 0};
    return !strcmp(lower, "iso") || !strcmp(lower, "cso") || !strcmp(lower, "zso") ||
           !strcmp(lower, "chd") || !strcmp(lower, "pbp");
}

static bool child(const NkDirSizedEntry *entry, void *ctx) {
    PlayerCollectionWork *work = ctx;
    if (stopped(work)) return false;
    if (entry->kind == NK_DIR_ENTRY_LINK ||
        (entry->kind == NK_DIR_ENTRY_FILE && !player_collection_candidate(entry->name)))
        return true;
    char path[NK_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s%c%s", work->folder, nk_platform_path_separator(),
                     entry->name);
    if (n < 0 || (size_t)n >= sizeof(path))
        return publish(work, NULL, entry->name, NK_UI_STR(COLLECTION_LONG));
    if (entry->kind == NK_DIR_ENTRY_DIR) return push(work, path);
    return publish(work, path, NULL, NULL);
}

/* The listing gives no kind here. A name without an ending may be a folder, so it counts. */
static bool skipped(const char *name, void *ctx) {
    const char *ext = strrchr(name, '.');
    if (ext && ext != name && strlen(ext) <= 5 && !player_collection_candidate(name)) return !stopped(ctx);
    return publish(ctx, NULL, name, NK_UI_STR(COLLECTION_UNREAD));
}

static void look(void *ctx) {
    PlayerCollectionWork *work = ctx;
    while (work->paths && !stopped(work)) {
        Path *path = work->paths;
        work->paths = path->next;
        const char *name = path->name;
        bool tree = player_stage_is_content_uri(name);
        if (tree || (!nk_platform_path_is_device(name) && nk_platform_dir_exists(name))) {
            /* Links in a folder are left out, so this one is the player's own choice. */
            char target[NK_MAX_PATH];
            bool link = !tree && nk_platform_inspect_entry(name, &(uint64_t){0}) != NK_ENTRY_DIRECTORY;
            bool ok = !link || nk_platform_real_path(name, target, sizeof(target));
            work->folder = link ? target : name;
            if (ok) ok = tree ? work->documents && work->documents(name, document, work)
                              : nk_platform_list_dir_sized(work->folder, child, skipped, work);
            if (!ok) publish(work, NULL, name, NK_UI_STR(COLLECTION_FOLDER_ERROR));
            else if (!work->again[0] && (!tree || !work->multiple) && strlen(name) < sizeof(work->again))
                strcpy(work->again, name);
        } else if (player_collection_candidate(name)) {
            publish(work, name, NULL, NULL);
        } else if (!work->multiple && !nk_platform_file_exists(name)) {
            publish(work, NULL, name, NK_UI_STR(COLLECTION_FOLDER_ERROR));
        }
        free(path);
    }
    atomic_store(&work->done, true);
}

static void summary(PlayerCollection *list) {
    bool result = list->phase == PLAYER_COLLECTION_RESULT;
    char *line = list->line;
    size_t cap = sizeof(list->line);
    if (result)
        snprintf(line, cap, list->added == 1 ? NK_UI_STR(COLLECTION_ONE) :
                 NK_UI_STR(COLLECTION_RESULT), list->added);
    else if (list->found == 1 && list->phase == PLAYER_COLLECTION_REVIEW)
        snprintf(line, cap, "%s", NK_UI_STR(DISC_GAME_FOUND));
    else
        snprintf(line, cap, list->phase == PLAYER_COLLECTION_LOOKING ?
                 NK_UI_STR(COLLECTION_LOOKING) : NK_UI_STR(COLLECTION_FOUND), list->found);
    if (list->duplicates)
        snprintf(line + strlen(line), cap - strlen(line), NK_UI_STR(COLLECTION_COPIES), list->duplicates);
    if (list->skipped)
        snprintf(line + strlen(line), cap - strlen(line), NK_UI_STR(COLLECTION_SKIPS), list->skipped);
    if (list->no_room)
        snprintf(line + strlen(line), cap - strlen(line), NK_UI_STR(COLLECTION_NO_ROOM), list->no_room);
    snprintf(list->button, sizeof(list->button),
             result ? (list->selected == 1 ? NK_UI_STR(COLLECTION_SETUP_ONE) : NK_UI_STR(COLLECTION_SETUP))
                    : (list->selected == 1 ? NK_UI_STR(COLLECTION_ADD_ONE) : NK_UI_STR(COLLECTION_ADD)),
             list->selected);
}

/* A game that was added but not set up, and whose file is now somewhere else. */
static bool moved(const GameRecord *old, const GameRecord *found) {
    return old->needs_disc_setup && strcmp(old->iso_path, found->iso_path) &&
           nk_platform_path_missing(old->iso_path);
}

static void receive(PlayerApp *app, Result *item) {
    PlayerCollection *list = &app->collection;
    PlayerCollectionRow *row = &item->row;
    const char *id = row->game.disc_id;
    if (!row->reason) {
        int owned = player_app_find_game_by_disc_id(app, id);
        if (owned >= 0 && !moved(&app->games[owned], &row->game))
            row->reason = NK_UI_STR(COLLECTION_OWNED);
        /* Until setup there is no content hash. Keep one candidate and one note per ID. */
        for (size_t i = 0; i < list->count; i++) {
            const PlayerCollectionRow *other = list->rows[i];
            if (strcmp(other->game.disc_id, id)) continue;
            if (other->reason) {
                free(item);
                return;
            }
            row->reason = NK_UI_STR(COLLECTION_COPY);
        }
        if (row->reason) list->duplicates++;
        else {
            list->found++;
            list->selected++;
            row->ticked = true;
        }
    } else list->skipped++;
    if (list->count == list->capacity) {
        size_t cap = list->capacity ? list->capacity * 2u : 32u;
        void *rows = cap <= SIZE_MAX / sizeof(*list->rows) && cap > list->capacity ?
                     realloc(list->rows, cap * sizeof(*list->rows)) : NULL;
        if (!rows) {
            free(item);
            atomic_store(&list->work->cancel, true);
            snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_STOP));
            return;
        }
        list->capacity = cap;
        list->rows = rows;
    }
    list->rows[list->count++] = row;
}

static void release(PlayerCollectionWork *work) {
    if (!work) return;
    nk_platform_thread_join(work->thread);
    while (work->paths) {
        Path *path = work->paths;
        work->paths = path->next;
        free(path);
    }
    while (work->ready) {
        Result *next = work->ready->next;
        free(work->ready);
        work->ready = next;
    }
    Result *item = atomic_load(&work->pending);
    while (item) {
        Result *next = item->next;
        free(item);
        item = next;
    }
    free(work->library);
    free(work);
}

static PlayerCollectionWork *make_work(void) {
    PlayerCollectionWork *work = calloc(1, sizeof(*work));
    if (work) {
        atomic_init(&work->done, false);
        atomic_init(&work->cancel, false);
        atomic_init(&work->pending, NULL);
    }
    return work;
}

bool player_collection_start(PlayerApp *app, const char *const *paths, size_t count) {
    PlayerCollection *list = &app->collection;
    if (!paths || !count || list->work || list->rows) return false;
    PlayerCollectionWork *work = make_work();
    if (!work) return false;
    work->documents = app->walk_documents;
    work->multiple = count > 1;
    while (count && paths[count - 1] && push(work, paths[count - 1])) count--;
    if (count || !nk_platform_thread_start(&work->thread, look, work)) {
        release(work);
        return false;
    }
    list->work = work;
    list->phase = PLAYER_COLLECTION_LOOKING;
    summary(list);
    player_app_set_view(app, VIEW_INSPECTING);
    return true;
}

/* A later visit can set up any games still waiting, even after a restart. */
bool player_collection_pending(PlayerApp *app, int index) {
    PlayerCollection *list = &app->collection;
    if (list->work || list->phase != PLAYER_COLLECTION_CLOSED) return false;
    list->rows = calloc((size_t)app->game_count, sizeof(*list->rows));
    if (!list->rows) return false;
    for (int i = 0; i < app->game_count; i++) {
        if (!app->games[i].needs_disc_setup || (index >= 0 && index != i)) continue;
        PlayerCollectionRow *row = calloc(1, sizeof(*row));
        if (!row) {
            player_collection_close(app);
            return false;
        }
        row->game = app->games[i];
        row->ticked = true;
        list->rows[list->count++] = row;
    }
    if (!list->count) {
        player_collection_close(app);
        return false;
    }
    list->selected = list->added = list->count;
    list->phase = PLAYER_COLLECTION_RESULT;
    summary(list);
    snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_PENDING));
    player_app_set_view(app, VIEW_INSPECTING);
    return true;
}

static bool cancelled(void *ctx) {
    return stopped(ctx);
}

static bool prepare(PlayerCollectionWork *work, PlayerCollectionRow *row) {
    GameRecord *game = &row->game;
    PlayerPsnPackage package = {0};
    PlayerPsnConvertCallbacks hooks = {NULL, cancelled, work};
    char code[64];
    const char *path = game->iso_path;
    if (row->profile_refused) return false;
    if (player_path_is_pbp_package(path)) {
        if (!player_psn_package_inspect(path, &package, code, sizeof(code), row->error, sizeof(row->error)) ||
            package.homebrew || strcmp(package.disc_id, game->disc_id) ||
            !player_psn_package_convert(&package, &hooks, code, sizeof(code), row->error, sizeof(row->error)))
            return false;
    } else if (nk_disc_image_format(path) != NK_DISC_FORMAT_NONE) {
        if (!player_disc_image_inspect(path, &package, code, sizeof(code), row->error, sizeof(row->error)))
            return false;
        strcpy(package.library_path, work->library->library_path);
        package.expect_disc = game->disc_id;
        if (!player_disc_image_expand(&package, &hooks, code, sizeof(code), row->error, sizeof(row->error)))
            return false;
    }
    const char *iso = package.iso_path[0] ? package.iso_path : path;
    IsoInspectResult inspected;
    if (!iso_inspect_file(iso, &inspected) || !inspected.param_sfo_parsed ||
        strcmp(inspected.disc_id, game->disc_id)) return false;
    GameRecord ready = {0};
    if (!iso_populate_game(&ready, iso, iso == path ? NULL : path, &inspected, work->root, false,
                           row->error, sizeof(row->error))) return false;
    strcpy(ready.document_name, game->document_name);
    *game = ready;
    return true;
}

static void replace(GameRecord *record, const GameRecord *ready) {
    GameRecord copy = *ready;
    copy.learn_from_play = record->learn_from_play;
    strcpy(copy.last_played, record->last_played);
    *record = copy;
}

static bool replace_preview(NkLibrary *lib, const GameRecord *ready) {
    const char *source = *ready->source_image_path ? ready->source_image_path : ready->iso_path;
    for (int i = 0; i < lib->count; i++) {
        GameRecord *record = &lib->entries[i];
        if (!record->needs_disc_setup || strcmp(record->disc_id, ready->disc_id) ||
            strcmp(record->iso_path, source)) continue;
        replace(record, ready);
        return true;
    }
    return false;
}

static void save(void *ctx) {
    PlayerCollectionWork *work = ctx;
    PlayerCollection *list = work->saving;
    NkLibrary *lib = work->library;
    char path[NK_MAX_PATH];
    strcpy(path, lib->library_path);
    NkFileLock lock;
    if (work->setup) {
        list->added = list->skipped = 0;
        for (size_t i = 0; i < list->count && !stopped(work); i++) {
            PlayerCollectionRow *row = list->rows[i];
            if (row->ticked && !prepare(work, row)) {
                row->reason = row->error[0] ? row->error : NK_UI_STR(COLLECTION_CHANGED);
                row->ticked = false;
                list->skipped++;
            }
        }
    }
    work->failed = true;
    if (!atomic_load(&work->cancel) && nk_library_lock_acquire(&lock, path, NK_LIBRARY_LOCK_TIMEOUT_MS) == NK_OK) {
        if (nk_library_load(lib, path) == NK_OK) {
            for (size_t i = 0; i < list->count; i++) {
                PlayerCollectionRow *row = list->rows[i];
                if (!row->ticked) continue;
                if (work->setup) {
                    if (replace_preview(lib, &row->game)) {
                        list->added++;
                        continue;
                    }
                    row->reason = NK_UI_STR(COLLECTION_CHANGED);
                    list->skipped++;
                } else {
                    const GameRecord *owned = nk_library_find_by_disc_id(lib, row->game.disc_id);
                    if (owned && moved(owned, &row->game)) {
                        replace(&lib->entries[owned - lib->entries], &row->game);
                        list->added++;
                        continue;
                    }
                    if (!owned && nk_library_add_fresh(lib, &row->game) == NK_OK) {
                        list->added++;
                        continue;
                    }
                    if (owned) {
                        row->reason = NK_UI_STR(COLLECTION_OWNED);
                        list->duplicates++;
                    } else if (lib->count == NK_MAX_GAMES) {
                        row->reason = NK_UI_STR(COLLECTION_FULL);
                        list->no_room++;
                    } else {
                        row->reason = NK_UI_STR(COLLECTION_UNREAD);
                        list->skipped++;
                    }
                }
                row->ticked = false;
            }
            work->failed = atomic_load(&work->cancel) || (list->added && nk_library_save(lib, path) != NK_OK);
            nk_platform_file_change_identity(path, &work->saved[0], &work->saved[1], &work->saved[2]);
        }
        nk_platform_file_lock_release(&lock);
    }
    atomic_store(&work->done, true);
}

static bool write_selection(PlayerApp *app, bool setup) {
    PlayerCollection *list = &app->collection;
    if (!list->selected || list->work) return false;
    PlayerCollectionWork *work = make_work();
    if (!work) return false;
    work->library = malloc(sizeof(*work->library));
    work->saving = list;
    work->setup = setup;
    if (setup) {
        (void)player_app_data_root(app, work->root, sizeof(work->root));
        for (size_t i = 0; i < list->count; i++) {
            PlayerCollectionRow *row = list->rows[i];
            row->profile_refused = player_app_title_profile_refusal_for_disc(
                app, row->game.disc_id, row->error, sizeof(row->error));
        }
    }
    if (work->library) strcpy(work->library->library_path, app->library.library_path);
    if (!work->library || !app->library.library_path[0] ||
        !nk_platform_thread_start(&work->thread, save, work)) {
        release(work);
        return false;
    }
    list->phase = setup ? PLAYER_COLLECTION_SETUP : PLAYER_COLLECTION_SAVING;
    list->work = work;
    snprintf(list->line, sizeof(list->line), "%s",
             setup ? NK_UI_STR(DISC_CHECKING_BADGE) : NK_UI_STR(COLLECTION_SAVING));
    return true;
}

bool player_collection_add(PlayerApp *app) {
    return app->collection.phase == PLAYER_COLLECTION_REVIEW && write_selection(app, false);
}

bool player_collection_setup(PlayerApp *app) {
    return app->collection.phase == PLAYER_COLLECTION_RESULT && write_selection(app, true);
}

/* A disc check can save its result after the worker did. The file then has both. */
static void take_library(PlayerApp *app, PlayerCollectionWork *work) {
    char path[NK_MAX_PATH];
    uint64_t now[3];
    strcpy(path, work->library->library_path);
    nk_platform_file_change_identity(path, &now[0], &now[1], &now[2]);
    if (!memcmp(now, work->saved, sizeof(now)) || nk_library_load(work->library, path) == NK_OK)
        app->library = *work->library;
    player_app_sync_library(app);
    player_app_note_library_load(app, NK_OK);
}

void player_collection_poll(PlayerApp *app) {
    PlayerCollection *list = &app->collection;
    PlayerCollectionWork *work = list->work;
    for (PlayerCollectionWork **at = &list->ended; *at;) {
        PlayerCollectionWork *old = *at;
        if (!atomic_load(&old->done)) {
            at = &old->next;
            continue;
        }
        *at = old->next;
        release(old);
    }
    if (!work) return;
    bool done = atomic_load(&work->done);
    if (list->phase == PLAYER_COLLECTION_LOOKING) {
        /* A fast disk can publish a whole library between frames. Spread the
           duplicate checks across frames so input, progress and Cancel stay live. */
        if (!work->ready) {
            Result *pending = atomic_exchange(&work->pending, NULL);
            while (pending) {
                Result *next = pending->next;
                pending->next = work->ready;
                work->ready = pending;
                pending = next;
            }
        }
        for (unsigned i = 0; work->ready && i < 16; ++i) {
            Result *item = work->ready;
            work->ready = item->next;
            receive(app, item);
        }
        done = done && !work->ready && !atomic_load(&work->pending);
        if (done) {
            list->phase = PLAYER_COLLECTION_REVIEW;
            if (!work->failed && !atomic_load(&work->cancel)) strcpy(list->folder, work->again);
        }
        summary(list);
        if (atomic_load(&work->cancel) || (done && work->failed)) {
            list->selected = 0;
            list->phase = PLAYER_COLLECTION_DONE;
            snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_STOP));
        }
    } else if (done && work->saving) {
        if (!work->failed) {
            take_library(app, work);
            if (!work->setup && list->folder[0]) {
                strcpy(app->settings.collection_folder, list->folder);
                (void)player_app_persist_settings(app);
            }
        }
        list->phase = work->setup || work->failed ? PLAYER_COLLECTION_DONE : PLAYER_COLLECTION_RESULT;
        list->selected = work->failed ? 0 : list->added;
        for (size_t i = 0; i < list->count; i++) {
            PlayerCollectionRow *row = list->rows[i];
            if (!row->ticked || work->failed) {
                row->ticked = false;
                if (!row->reason) row->reason = work->failed ? NK_UI_STR(COLLECTION_FAILED) :
                                                              NK_UI_STR(COLLECTION_NOT_SELECTED);
            }
        }
        if (work->failed) {
            list->added = 0;
            snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_FAILED));
        } else if (work->setup) {
            if (!atomic_load(&work->cancel) && list->added && !player_collection_queue(app))
                snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_QUEUE));
            else
                snprintf(list->line, sizeof(list->line), NK_UI_STR(COLLECTION_FINISHED),
                         list->added, list->skipped);
        } else summary(list);
    }
    if (done) {
        list->work = NULL;
        bool discard = work->setup && atomic_load(&work->cancel);
        release(work);
        if (discard) player_collection_close(app);
    }
}

void player_collection_tick(PlayerApp *app, size_t index) {
    PlayerCollection *list = &app->collection;
    if (list->phase != PLAYER_COLLECTION_REVIEW && list->phase != PLAYER_COLLECTION_RESULT) return;
    bool all = index == SIZE_MAX;
    bool select = list->selected == 0;
    for (size_t i = all ? 0 : index; i < list->count; i++) {
        PlayerCollectionRow *row = list->rows[i];
        if (!row->reason && (!all || row->ticked != select)) {
            row->ticked = !row->ticked;
            if (row->ticked) list->selected++;
            else list->selected--;
        }
        if (!all) break;
    }
    summary(list);
    if (!list->found && list->phase == PLAYER_COLLECTION_RESULT)
        snprintf(list->line, sizeof(list->line), "%s", NK_UI_STR(COLLECTION_PENDING));
}

void player_collection_close(PlayerApp *app) {
    PlayerCollection *list = &app->collection;
    if (list->phase == PLAYER_COLLECTION_SAVING) return;
    if (list->phase == PLAYER_COLLECTION_SETUP) {
        atomic_store(&list->work->cancel, true);
        return;
    }
    PlayerCollectionWork *ended = list->ended;
    if (list->work) {
        atomic_store(&list->work->cancel, true);
        list->work->next = ended;
        ended = list->work;
    }
    for (size_t i = 0; i < list->count; i++) free(list->rows[i]);
    free(list->rows);
    *list = (PlayerCollection){.ended = ended};
    player_app_set_view(app, VIEW_LIBRARY);
}

void player_collection_shutdown(PlayerApp *app) {
    PlayerCollection *list = &app->collection;
    if (list->work) {
        atomic_store(&list->work->cancel, true);
        release(list->work);
        list->work = NULL;
    }
    while (list->ended) {
        PlayerCollectionWork *next = list->ended->next;
        release(list->ended);
        list->ended = next;
    }
    for (size_t i = 0; i < list->count; i++) free(list->rows[i]);
    free(list->rows);
    memset(list, 0, sizeof(*list));
}
