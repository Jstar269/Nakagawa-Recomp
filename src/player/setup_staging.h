/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NAKAGAWA_SETUP_STAGING_H
#define NAKAGAWA_SETUP_STAGING_H

#include "nk_types.h"
#include "nk_platform.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

const char *player_stage_extraction_text(NkHostKind host, NkResult result);

typedef bool (*PlayerStageCancelCallback)(void *userdata);
/* File counts track the stable inventory copied from the disc. They exclude
 * files materialized from XB archives and optional local support PRXs. */
typedef void (*PlayerStageProgressCallback)(const char *current_path,
                                            int percent,
                                            size_t files_extracted,
                                            size_t total_files,
                                            void *userdata);

typedef struct {
    PlayerStageCancelCallback is_cancelled;
    PlayerStageProgressCallback on_progress;
    void *userdata;
} PlayerStageCallbacks;

/* Counts produced by the native XB walk. These are staging facts, not a
 * claim that a runtime or a private title acceptance route is ready. */
typedef struct {
    uint32_t extracted_asset_count;
    uint32_t extracted_audio_count;
    uint32_t extracted_visual_count;
    uint32_t extracted_layout_count;
} PlayerStageSummary;

/* Build one isolated game staging tree from the selected ISO. The caller
 * supplies the exact `.staging_<disc_id>` destination; this function refuses
 * to reuse an existing tree, extracts EBOOT.BIN and the title's configured
 * loose-content roots, and invokes the native XB decoder for every copied
 * .xb/.xbN archive. If the user's standard PPSSPP dump locations contain the
 * three known already-decrypted support PRXs, they are copied into
 * `EXTRACTED/decrypted/` as an optional local bridge; no decryption is
 * performed. `summary` may be NULL. The player reaches this only through
 * player_stage_title below; the native tests call it directly. */
NkResult player_stage_game_with_summary(const char *iso_path,
                                        const char *staging_root,
                                        const char *const *loose_content_roots,
                                        size_t loose_content_root_count,
                                        const PlayerStageCallbacks *callbacks,
                                        PlayerStageSummary *summary,
                                        char *error_message,
                                        size_t error_message_size);

/* Remove a staging tree created by player_stage_game_with_summary after a
 * failed or cancelled attempt. The function only accepts a basename beginning
 * with `.staging_`, so callers cannot accidentally hand it a general data
 * root. */
bool player_stage_discard(const char *staging_root);

/* One title's staging request. Every route that installs a disc's files (the
 * setup wizard's worker, `--stage-only`, `--launch-now`, and `nk_cli prepare`
 * through the player) fills this from the title's manifest and calls
 * player_stage_title; none of them stages or promotes a tree on its own. */
typedef struct {
    const char *iso_path;
    /* The per-user data root. The title's files live in <root>/games/<disc>. */
    const char *user_data_root;
    const char *disc_id;
    /* PARAM.SFO disc version; part of the identity a reused tree must match. */
    const char *disc_version;
    const char *const *loose_content_roots;
    size_t loose_content_root_count;
    /* The manifest's filesystem.data_root ("" or NULL when the title has none).
     * When it lies under a loose-content root, the staged tree must contain it. */
    const char *data_root;
} PlayerStageTitleRequest;

/* True when the title's data root lies under one of its loose-content roots,
 * so its data can only come from the disc and the title needs staging before
 * it can start. A title whose data root is resolved elsewhere (or has none)
 * needs only its executable. */
bool player_stage_title_takes_data_from_disc(const PlayerStageTitleRequest *request);

/* True when the staged tree's record says it came from a disc image with another write time than
 * iso_path has now: the image was patched or replaced (#5570). False when that can't be told, as
 * for a tree an older version staged. */
bool player_stage_image_changed(const char *prepared_root, const char *iso_path);

/* Whether prepared_root holds the files of the disc with this ID, version and image size, by its
 * record. False without one, as builds before the record left it. */
bool player_stage_tree_is_of(const char *prepared_root, const char *disc_id,
                             const char *disc_version, uint64_t iso_size);

typedef enum {
    /* The disc's files were extracted now and moved into place. */
    PLAYER_STAGE_TITLE_STAGED = 0,
    /* A complete tree staged earlier from the same disc was already in place. */
    PLAYER_STAGE_TITLE_REUSED = 1
} PlayerStageTitleOutcome;

/* Stage one title into the per-user data root as a single transaction:
 *
 *   1. take the title's staging lock (a second staging of the same title, in
 *      this or another process, is refused rather than allowed to share files);
 *   2. when `games/<disc>` is missing, put back the tree an interrupted
 *      replacement set aside: the new complete tree when its staging record
 *      matches this request, otherwise the previous tree;
 *   3. reuse an existing `games/<disc>` tree when its staging record matches
 *      this request and every required folder is present (a leftover beside
 *      it is removed when it can be, and never blocks the reuse);
 *   4. otherwise clear what an interrupted earlier attempt left behind (its
 *      unpromoted `.staging_<disc>` tree or a replaced tree it did not finish
 *      removing), extract into `.staging_<disc>`, validate it, write its
 *      staging record, and promote it with one directory rename. An older or
 *      incomplete tree is replaced only after the new one is complete, and is
 *      restored if the replacing rename fails.
 *
 * An interruption at any point leaves either the previous tree or the new
 * complete tree, never a partial one, at `games/<disc>` or set aside for the
 * next call to put back there; that call finishes the cleanup and stages
 * again when it must. On success `prepared_root` receives the
 * promoted directory and `summary` the extracted counts (restored from the
 * staging record when the tree was reused). On failure `message` holds a
 * bracketed boundary code, a plain sentence, and what to do next. On success it
 * is empty, or names the folder that keeps a replaced tree with other files
 * than the new one. */
NkResult player_stage_title(const PlayerStageTitleRequest *request,
                            const PlayerStageCallbacks *callbacks,
                            PlayerStageSummary *summary,
                            PlayerStageTitleOutcome *outcome,
                            char *prepared_root, size_t prepared_root_size,
                            char *message, size_t message_size);

/* True when path is an Android Storage Access Framework content:// URI (#3444). */
bool player_stage_is_content_uri(const char *path);

/* Extract and sanitize the basename of a picked content:// document. Refuses
 * malformed UTF-8 and preserves the extension when shortening a long basename. */
bool player_stage_content_uri_filename(const char *uri, const char *fallback_name,
                                       char *out_name, size_t out_size,
                                       char *error, size_t error_size);

/* Some document providers supply opaque IDs. Require a name that the PGF
 * importer can use and report the provider's unusable name on refusal. */
bool player_stage_content_uri_font_filename(const char *uri, char *name, size_t name_size,
                                            char *error, size_t error_size);

/* A picked document's name for a message, from the display name its provider reported: the
 * last path part, without control characters, cut at a whole character to fit out. Empty
 * when the provider gave no name or one that is not UTF-8. Never used as a path. */
void player_stage_document_label(const char *display_name, char *out, size_t out_size);

#ifdef NK_PLAYER_STATE_TEST_SEAMS
/* Refuse the selected sync in the import's file-then-directory sequence. */
void player_stage_import_test_fail_sync(unsigned nth);
/* The next copy finds the disk full when it writes its last bytes out. */
void player_stage_import_test_fill_disk(void);
#endif

/* Only direct, app-owned imports qualify. External originals and nested paths
 * are outside the removal scope. Asks the write record, the file's identity and its size, and
 * reads none of the file, so a copy written over in place at the same size still qualifies:
 * enough to name the copy, never enough to delete it (#5531). */
bool player_stage_path_is_imported_disc(const char *path);
/* What a checked import was when its bytes were read. */
typedef struct {
    uint64_t change, volume, file_id;
} PlayerStageImportProof;
/* The check's progress in bytes; false stops it. */
typedef bool (*PlayerStageImportStepFn)(void *ctx, uint64_t done, uint64_t total);
/* The full check before a deletion: every byte against the write record. It reads the whole
 * file, up to 2 GB, so it runs on a worker. False when the file is not the copy Nakagawa
 * wrote, cannot be read, or the step stopped it. */
bool player_stage_check_imported_disc(const char *path, PlayerStageImportStepFn step, void *step_ctx,
                                      PlayerStageImportProof *proof);
/* The imports lock, held over a check and the deletion after it. An import that is being copied,
 * or one that was declined and is still being read, holds the same lock (#5531). */
typedef struct PlayerStageImportHold PlayerStageImportHold;
/* Takes the lock, waiting up to wait_ms for whoever has it; go_on is asked meanwhile, and false
 * ends the wait. 1 = held, 0 = another still has it, -1 = the lock cannot be taken at all. */
int player_stage_hold_imports(PlayerStageImportHold **hold, unsigned wait_ms,
                              bool (*go_on)(void *ctx), void *go_on_ctx);
void player_stage_release_imports(PlayerStageImportHold *hold);
/* Deletes the checked copy and its record, when the file is still the one that was checked.
 * Only under the imports lock. */
bool player_stage_remove_checked_import(const char *path, const PlayerStageImportProof *proof,
                                        const PlayerStageImportHold *hold);
/* All of it at once: the lock without a wait, the check and the deletion. */
bool player_stage_remove_imported_disc(const char *path);
#ifdef NK_PLAYER_STATE_TEST_SEAMS
/* Every byte the full check has read in this process. */
uint64_t player_stage_test_hashed_bytes(void);
#endif
bool player_stage_same_import_path(const char *left, const char *right);

typedef struct PlayerStageImportLease PlayerStageImportLease;
/* The copy owns its receipt and file until the library commits. The lease
 * excludes recovery by another launcher until it is released. Finishing one that was not
 * committed checks the whole copy before it deletes it, so that runs on a worker (#5531). */
bool player_stage_finish_import(PlayerStageImportLease *lease, bool committed);
/* Release the lease without reading the copy. Recovery takes any pending record. */
void player_stage_release_import_lease(PlayerStageImportLease *lease);
/* At start: resolve what an interrupted import left, then delete the unused imports below. */
bool player_stage_recover_imports(const char *library_path);
/* A folder that player_stage_import_stream_verified copies into as PLAYER_STAGE_INBOX_COPY (its
 * `save_as`), taken for one job: from before its copy until the copied file has gone to its place or is
 * deleted. The copy's own lock ends with the copy, and a copy still to be checked or used would then be
 * a crash's leftover to any other window. The hold ends with the process, so a crash never keeps it.
 * Only the copy, by its name, is ever deleted there: a player may keep a file in the folder (#6036). */
#define PLAYER_STAGE_INBOX_COPY "nakagawa-temporary-copy.zip"
typedef struct PlayerStageInbox PlayerStageInbox;
/* Takes the folder, made when it is missing, and deletes the copy a crash left. NULL when it can't
 * be had, with *in_use set when another job has it or that copy could not be removed. */
PlayerStageInbox *player_stage_take_inbox(const char *dir, bool *in_use);
void player_stage_release_inbox(PlayerStageInbox *inbox);
/* Deletes the copy a crash left in such a folder, unless a job has it. True when no copy is there;
 * false when the folder is in use or the copy could not be removed. */
bool player_stage_clear_inbox(const char *dir);
/* Whether something else lies in a taken folder under the copy's name, or the name it is written as, so
 * that no copy can be made: a folder, a link or, on Windows, a file in another spelling. The sweep left
 * it, so Nakagawa did not make it. `path` gets its full path. */
bool player_stage_inbox_blocked(const char *dir, char path[NK_MAX_PATH]);
/* Whether `path` is the copy in such a folder, whole or still being written, by whatever name. */
bool player_stage_is_inbox_copy(const char *dir, const char *path);
/* <app data>/imports/program-files: where a picked decrypted program file (#4871) is copied to and
 * checked before it moves to its game's folder. player_stage_recover_imports empties it, so a copy
 * a killed app left there does not stay. */
bool player_stage_program_inbox(char *out, size_t out_size);
/* <app data>/imports/android-file: the same for a picked .nkandroid file, on its way to the package
 * inbox. */
bool player_stage_android_file_inbox(char *out, size_t out_size);
/* Whether something other than the library still names the import at path. */
typedef bool (*PlayerStageImportWantedFn)(void *ctx, const char *path);
/* Delete each import, by the rule of player_stage_path_is_imported_disc, that neither the library
 * file nor wanted (NULL for none) names. Deletes nothing while an import runs or waits, or when
 * the library file itself cannot be read. False when something is left to try again. */
bool player_stage_clean_unused_imports(const char *library_path, PlayerStageImportWantedFn wanted,
                                       void *ctx);

/* A positive read returns that many bytes, zero is EOF, and a negative value
 * is a provider read error. Expected bytes are -1 for an unknown stream size. */
typedef ptrdiff_t (*PlayerStageReadFn)(void *ctx, void *buf, size_t cap);
typedef struct {
    uint64_t max_bytes;
    int64_t expected_bytes;
    /* What a file over max_bytes is told where there is no smaller one to choose; NULL
     * names the limit and asks for a smaller file. */
    const char *too_large;
    bool keep_digest;
    /* The copy's file name in the folder instead of the picked file's; NULL keeps that. */
    const char *save_as;
    PlayerStageImportLease **lease;
    const char *library_path;
    bool (*cancelled)(void *ctx);
    void (*progress)(void *ctx, uint64_t copied, int64_t expected);
    /* For a dedicated inbox (fonts, program files): process exactly
     * this file under the import lock, then remove the temporary copy unless it was moved. Its
     * result is the import's; a copy that stays behind only goes to the log. */
    bool (*consume)(void *ctx, const char *path, const char *name, char *error, size_t error_size);
    void *callback_ctx;
} PlayerStageImportOptions;

/* What an import says of a file over max_bytes, for a caller with its own words for that. */
#define PLAYER_STAGE_IMPORT_TOO_LARGE "The picked file is larger than the supported import limit."

/* Apply metadata before opening the stream. A raw display name is distinct
 * from a percent-encoded document ID. Size -1 means the provider omitted it. */
bool player_stage_prepare_document(const char *uri, const char *display_name, int64_t provider_size,
                                   bool font, PlayerStageImportOptions *options,
                                   char *name, size_t name_size, char *error, size_t error_size);

/* Write, sync and hash a private temporary copy, compare its read-back to
 * the streamed bytes, and promote the checked copy without replacing a file.
 * With a lease (a picked disc) the copy gets a folder of its own in dest_dir;
 * the same bytes imported before are used where they are.
 * A permanent copy's SHA-256 is kept beside it in a hidden write record. */
bool player_stage_import_stream_verified(PlayerStageReadFn read_fn, void *read_ctx,
                                         const char *dest_dir, const char *filename,
                                         const PlayerStageImportOptions *options,
                                         char *out_path, size_t out_path_size, char out_sha256[65],
                                         char *error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif /* NAKAGAWA_SETUP_STAGING_H */
