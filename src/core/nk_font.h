/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_FONT_H
#define NK_FONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../rt/pgf_api.h"
#include "nk_font_slots.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NK_FONT_STATUS_OK = 0,
    NK_FONT_STATUS_MISSING,
    NK_FONT_STATUS_INVALID
} NkFontStatus;

/* Where a slot's font comes from. Served in this order: the user's imported font, then the
 * project's font, then a named refusal (NK_FONT_SOURCE_NONE). */
typedef enum {
    NK_FONT_SOURCE_NONE = 0,
    NK_FONT_SOURCE_USER,
    NK_FONT_SOURCE_PROJECT
} NkFontSource;

#define NK_FONT_DETAIL_MAX 512
/* Plain-language status text: a per-slot detail or a per-file outcome. */
#define NK_FONT_TEXT_MAX 1024
#define NK_FONT_IMPORT_MAX_FILES 64

/* replacement: the slot's imported font is a replacement font (nk_font_is_replacement), served
 * but not the user's own PSP font. */
typedef struct {
    NkFontSource source;
    bool replacement;
    char detail[NK_FONT_TEXT_MAX];
} NkFontSlotState;

/* A registry Latin index resolves to its exact imported PGF, the nearest imported PGF in
 * the same nominal-size group, a legacy file when it is the cache's only Latin import, the
 * project PGF, or a legacy file as a last fallback when the project PGF is absent. served_index
 * is 0..15 for an indexed cache file, -1 for the project PGF, -2 for the legacy unindexed cache
 * entry, and -3 when no source exists. project_file names the served file for the project PGF, and
 * is NULL otherwise. project_style_index is the Latin index whose family and style that project
 * file carries: the requested index when its own project face served it, the regular sans-serif
 * index of a size group (0 or 8) when that face stood in, and -1 when no project file served. */
typedef struct {
    NkFontSource source;
    int served_index;
    const char *project_file;
    int project_style_index;
    bool replacement; /* an imported file serves the index and it is a replacement font */
} NkFontLatinResolution;

typedef struct {
    NkFontSource source;
    int served_index; /* as in NkFontLatinResolution */
    bool replacement; /* as in NkFontLatinResolution */
    char detail[160];
} NkFontLatinIndexState;

/* One PGF file read and checked: the reader's verdict, the file's size and SHA-256, the slot it
 * names (or -1 with the reason in slot_reason), and whether it is a replacement font. */
typedef struct {
    uint64_t size;
    char sha256[65];
    PgfVerdict verdict;
    int slot;
    bool replacement;
    char slot_reason[NK_FONT_DETAIL_MAX];
} NkFontInspection;

/* A replacement font is a valid PGF that is not a PSP's own font: one of the open replacement
 * fonts other programs ship in place of a PSP's, recognised by its exact SHA-256 (their headers
 * carry the console fonts' names), or a stand-in this project converted from an open font,
 * recognised by its font name ("Nakagawa Open ..."). The import accepts it, and every status
 * says what it is: it is never counted as the user's own. A pure function of the bytes;
 * sha256_hex is their lowercase digest (NkFontInspection.sha256). tools/nk_core/fonts.py
 * (is_replacement_font) applies the same rule. */
bool nk_font_is_replacement(const uint8_t *bytes, size_t length, const char *sha256_hex);
/* What a status or import line says of a replacement font (tools/nk_core/fonts.py REPLACEMENT_NOTE). */
#define NK_FONT_REPLACEMENT_NOTE "a replacement font, not your PSP's own"
/* True when sha256_hex names one of the known replacement files. */
bool nk_font_known_replacement_sha256(const char *sha256_hex);
/* The number of known replacement files, for tests. */
size_t nk_font_known_replacement_count(void);

/* Read one PGF file (at most NK_FONT_PGF_MAX_BYTES) and check it with the native reader and
 * the slot rule. Returns false with out_error naming the failure. */
bool nk_font_inspect_pgf(const char *file_path, NkFontInspection *out,
                         char *out_error, size_t error_len);

/* Structurally validate a PGF font file with the native reader. Computes the file size and
 * lowercase SHA-256 hex string (65 bytes including NUL). Returns false with a diagnostic
 * in out_error when the reader refuses the file. */
bool nk_font_validate_pgf(const char *file_path, uint64_t *out_size,
                          char *out_sha256, char *out_error, size_t error_len);

/* Retrieve the per-user font cache directory (<user_data_root>/fonts/v2). The per-user data
 * directory is the one font root: the importer, the launcher and the runtime all read it. If
 * user_data_root is NULL or empty, queries nk_platform_get_path(NK_PATH_DATA). */
bool nk_font_get_cache_dir(const char *user_data_root, char *out_dir, size_t max_len);

/* Check the imported-font manifest in the cache. MISSING: no manifest. INVALID: the manifest
 * or a listed file is malformed, mismatched, or refused by the reader. OK: every listed
 * file validates and names its slot. */
NkFontStatus nk_font_check_cache(const char *user_data_root,
                                 char *out_message,
                                 size_t message_max_len);
/* What exactly is wrong with the manifest when it cannot be read or is damaged, for a log: the
 * message above is one sentence for every cause. False, and empty, when nothing is. */
bool nk_font_manifest_problem(const char *user_data_root, char *out_cause, size_t cause_len);

/* The verdict for one slot of the cache. OK: the manifest lists the slot and the file checks.
 * NO_MANIFEST: the cache has no manifest. MANIFEST_INVALID: the manifest is unreadable, malformed,
 * another schema, or lists an entry this build does not accept. NOT_LISTED: the manifest is valid
 * and does not list the slot. FILE_INVALID: the listed file is unreadable, refused by the reader,
 * names another slot, or differs from its recorded size or SHA-256. */
typedef enum {
    NK_FONT_SLOT_CHECK_OK = 0,
    NK_FONT_SLOT_CHECK_NO_MANIFEST,
    NK_FONT_SLOT_CHECK_MANIFEST_INVALID,
    NK_FONT_SLOT_CHECK_NOT_LISTED,
    NK_FONT_SLOT_CHECK_FILE_INVALID
} NkFontSlotCheck;

/* Vouch for one slot's cache file as the import flow does: the manifest in user_data_root's
 * cache directory (the same directory nk_font_get_cache_dir names) must be valid and list the
 * slot, and the bytes of cache_file must match its recorded size and SHA-256 and be accepted by
 * the reader as that slot. cache_file must be an open handle on that slot's cache file. Its bytes
 * are read from the start, the handle is left at its start, and the file is hashed on every call.
 * reason must point to reason_len bytes the caller owns; it receives plain text for the caller to
 * name, on every verdict. On NK_FONT_SLOT_CHECK_OK, *replacement (when not NULL) says whether
 * those bytes are a replacement font (nk_font_is_replacement); it is false on any other verdict. */
NkFontSlotCheck nk_font_check_cache_slot_file(const char *user_data_root, NkFontSlot slot,
                                              FILE *cache_file, char *reason, size_t reason_len,
                                              bool *replacement);

/* Firmware Latin files are named ltn0.pgf through ltn15.pgf. The filename helper accepts
 * ASCII case variants and returns the file ordinal 0..15, or -1 when the name is not one of
 * those sixteen files. */
const char *nk_font_latin_index_filename(int index);
int nk_font_latin_index_from_filename(const char *name);
/* The project font file of a Latin index's own family and style (nkltn.pgf for index 0,
 * nkltns.pgf for 8, nkltnN.pgf for the others), or NULL outside 0..15. */
const char *nk_font_project_latin_index_file(int index);
/* The file name a PSP keeps the Japanese or Korean system font under in flash0:/font
 * (jpn0.pgf, kr0.pgf), which the slot's served name stands for. NULL for the Latin slot, whose
 * sixteen files nk_font_latin_index_filename names, and for any other value. */
const char *nk_font_slot_psp_filename(NkFontSlot slot);
NkFontSlotCheck nk_font_check_cache_latin_index_file(const char *user_data_root, int index,
                                                      FILE *cache_file, char *reason,
                                                      size_t reason_len);

/* Resolve one registry Latin index in this order: exact imported file, nearest imported file in
 * its eight-index size group (lower index wins a tie), an old single-file import when it is the
 * cache's only Latin import, project Latin PGF, then a legacy unindexed import as a last fallback
 * when the project PGF is unavailable. */
bool nk_font_resolve_latin_index(const char *user_data_root, const char *project_font_dir,
                                 int index, NkFontLatinResolution *out);
void nk_font_latin_index_states(const char *user_data_root, const char *project_font_dir,
                                NkFontLatinIndexState states[NK_FONT_LATIN_INDEX_COUNT]);

/* Per-slot preflight: the user's imported font when it validates, else the project font
 * at <project_root>/font/<slot file> when it validates, else NONE with the reason. */
void nk_font_slot_states(const char *user_data_root, const char *project_root,
                         NkFontSlotState states[NK_FONT_SLOT_COUNT]);

/* Name the slot for an accepted verdict (the rule the import flow applies). Returns the
 * slot, or -1 with the reason in reason. */
int nk_font_classify_verdict(const PgfVerdict *verdict, char *reason, size_t reason_len);

/* Two ways a PSP connected by USB shows its fonts as a drive on the PC:
 *  - custom firmware shows the PSP's system storage itself, read-only: the fonts are in
 *    <root>/font, next to the system folders <root>/kd and <root>/vsh (docs/SETUP.md, "Copying
 *    the fonts from your PSP");
 *  - Nakagawa Font Copy (src/psp_companion) copies them to the Memory Stick: <root>/NAKAGAWA/fonts. */
#define NK_FONT_PSP_SYSTEM_FOLDER "font"
#define NK_FONT_PSP_SYSTEM_MARK_A "kd"
#define NK_FONT_PSP_SYSTEM_MARK_B "vsh"
#define NK_FONT_PSP_COPY_PARENT "NAKAGAWA"
#define NK_FONT_PSP_COPY_FOLDER "fonts"

/* Look under each of roots, in order, for a PSP's font folder (the system storage's font folder
 * first, then the Font Copy folder) holding at least one .pgf file directly inside it. The first
 * such folder is written to out (empty when none); returns how many roots have one. A folder
 * whose path does not fit out is skipped. Nothing is read but folder listings. */
int nk_font_find_psp_folder_in(const char *const *roots, int root_count, char *out,
                               size_t out_len);

/* The same over the drives mounted now (nk_platform_list_drive_roots). */
int nk_font_find_psp_folder(char *out, size_t out_len);

/* How many of the eighteen PSP system fonts (Japanese, Korean and the sixteen Latin registry
 * indices) are served by the user's own import of exactly that font, not a stand-in and not a
 * replacement font. */
int nk_font_own_font_count(const char *user_data_root, const char *project_root);
/* The same count from states nk_font_slot_states and nk_font_latin_index_states already
 * returned, for a caller that holds them, so the manifests and font files are not read and
 * hashed a second time. */
int nk_font_own_font_count_from_states(
    const NkFontSlotState states[NK_FONT_SLOT_COUNT],
    const NkFontLatinIndexState latin_states[NK_FONT_LATIN_INDEX_COUNT]);
#define NK_FONT_PSP_FONT_COUNT (NK_FONT_LATIN_INDEX_COUNT + 2)

/* One file the import considered. imported is true when this file's bytes now serve the
 * slot named by slot; replacement when the reader accepted it and it is a replacement font. */
typedef struct {
    char name[256];
    int slot;
    int latin_index; /* 0..15 for a named ltnN.pgf, or -1 for a generic file */
    bool imported;
    bool replacement;
    /* Left out by design, and no failure: a font the reader accepted that names no slot and
     * is not named as one of the PSP's game fonts (nk_font_is_psp_font_filename), or a PSP's
     * arib.pgf. A file the reader refused, and a file that is named for a game font and was
     * not imported, are failures. */
    bool not_game_font;
    char detail[NK_FONT_TEXT_MAX];
} NkFontFileOutcome;

/* replacement_count: how many of the imported_count files are replacement fonts. */
typedef struct {
    int file_count;
    NkFontFileOutcome files[NK_FONT_IMPORT_MAX_FILES];
    bool slot_imported[NK_FONT_SLOT_COUNT];
    bool latin_index_imported[NK_FONT_LATIN_INDEX_COUNT];
    int imported_count;
    int replacement_count;
} NkFontImportResult;

/* Import the .pgf files directly inside folder (not subfolders). Each file is read and checked
 * by the native reader. ltn0.pgf..ltn15.pgf select their exact Latin indices; other files use
 * coverage classification and choose[slot] for generic slots. A generic slot named by several
 * files with no choice is not imported. Selected files are copied into the cache and the
 * manifest is rewritten; originals are not touched. Returns false with out_error when the
 * folder cannot be read or holds no .pgf. */
bool nk_font_import_folder(const char *user_data_root, const char *folder,
                           const char *const choose[NK_FONT_SLOT_COUNT],
                           NkFontImportResult *result, char *out_error, size_t error_len);

/* Import just the named .pgf in folder, using the same classification and cache
 * write as a folder import. The name must be a single file component. */
bool nk_font_import_named_file(const char *user_data_root, const char *folder, const char *name,
                               NkFontImportResult *result, char *out_error, size_t error_len);

/* nk_font_import_named_file for a file nk_font_check_named_file classified before, when the
 * bytes or the name may have changed since (a second copy from a document provider):
 * checked is that check's outcome, which must name a slot (false with out_error otherwise).
 * The file is imported only when it still names the same slot and Latin index. When it names
 * another, or no slot, or the reader refuses it or it cannot be read, nothing is written and
 * its outcome says that it changed: a failure, never a file left out by design
 * (not_game_font is false). */
bool nk_font_import_checked_file(const char *user_data_root, const char *folder, const char *name,
                                 const NkFontFileOutcome *checked, NkFontImportResult *result,
                                 char *out_error, size_t error_len);

/* Read and classify the named .pgf in folder as nk_font_import_named_file would, and stop
 * there: the outcome says which slot or Latin index the file names, or why it is refused.
 * Nothing is written and no font cache is touched. */
bool nk_font_check_named_file(const char *folder, const char *name, NkFontImportResult *result,
                              char *out_error, size_t error_len);

/* True for the file names of the PSP's eighteen game fonts, in any letter case: ltn0.pgf to
 * ltn15.pgf, jpn0.pgf and kr0.pgf. */
bool nk_font_is_psp_font_filename(const char *name);

/* Remove the imported font for each slot with remove[slot] set. Deletes only the cache's slot
 * files, and an empty folder that has the name of one. The manifest stops naming the slots first,
 * and is removed when no entry is left; when that fails, nothing is removed. A file that then
 * cannot be deleted gets its entry back, and the other named slots are still processed. When
 * every entry is back, the manifest has the bytes it had. Returns the number of slot files
 * removed. Returns -1 with out_error when a named file could not be deleted or the manifest could
 * not be rewritten or removed; out_error then gives the count of files that were removed when
 * there were any, what to do about a folder, the manifest problem, and each file that stayed, in
 * that order. A manifest that is there and cannot be read stops a call that
 * does not name every slot, before it removes anything; a damaged one is removed. */
#ifdef NK_PLAYER_STATE_TEST_SEAMS
/* Observe the import with its manifest snapshot and transaction lock held. */
void nk_font_test_on_manifest_read(void (*hook)(void *), void *ctx);
/* Observe the selected staging path before it is opened for exclusive creation. */
void nk_font_test_on_manifest_stage(void (*hook)(const char *, void *), void *ctx);
#endif
int nk_font_remove_imports(const char *user_data_root,
                           const bool remove[NK_FONT_SLOT_COUNT],
                           char *out_error, size_t error_len);

/* Resolve the active font directory for runtime launch. user_data_root is the per-user data
 * directory, the same root the import writes; a runtime root does not move it. If the cache
 * manifest is OK, resolves <user_data_root>/fonts/v2; else <fallback_root>/font when it exists. */
bool nk_font_resolve_directory(const char *user_data_root,
                               const char *fallback_root,
                               char *out_dir,
                               size_t max_len);

#ifdef __cplusplus
}
#endif

#endif /* NK_FONT_H */
