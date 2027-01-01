/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The shared Memory Stick (#2744): where it is and the record that says what state it is in.
 *
 * Every package launch uses one Memory Stick for all games, as a PSP does. It lives in the
 * per-user saves folder (NK_PATH_SAVES), so it follows that folder on every platform and in
 * portable mode and under --user-data-root, with no rule of its own:
 *
 *   <saves>/
 *     Memory Stick/               the shared stick, ms0:/ of every package launch
 *     Memory Stick.moving/        the stick while the first move builds it (renamed at commit)
 *     nakagawa-saves.json         the layout record below; outside the stick, so no game sees it
 *     .nakagawa-migration/        the move's plan, progress log and one record per old folder
 *     Kept copies/                the losing copy of each collision
 *     .nakagawa-stick.lock        held while a game runs or the move runs (one at a time)
 *     .nakagawa-stick.owner       the title of the game that holds the lock, for STICK_IN_USE
 *     .nakagawa-claims/           which stick paths each game used
 *     .nakagawa-install/          game data while it is copied from a disc (src/rt/savedata.c)
 *     <DISC_ID>/, <title ID>/, X???#####/, unidentified/
 *                                 the per-game sticks of v0.0.1 to v0.0.4, left in place
 *
 * nk_memstick_layout_paths names every one of these, so the move, the launcher and the player
 * all build them here; nk_memstick_layout_is_reserved_name tells the move which entries of
 * <saves> are this layout's own and never an old per-game folder.
 *
 * The layout record, <saves>/nakagawa-saves.json:
 *
 *   {
 *     "schema_version": 1,
 *     "layout": "shared-memory-stick",
 *     "stick": "Memory Stick",
 *     "state": "moving",
 *     "written_by": "0.1.0",
 *     "sources": [
 *       {"slot": "ULUS99999", "status": "moved", "record": ".nakagawa-migration/ULUS99999.json"},
 *       {"slot": "XABC12345", "status": "pending", "reason": "MIGRATION_SOURCE_UNREADABLE"}
 *     ]
 *   }
 *
 * - "state" is "moving" until the stick is in place and complete, then "ready".
 * - Each source is one folder directly in <saves>. Its "status" is "moved" (its units are on the
 *   stick; "record" names the per-source record under .nakagawa-migration/), "pending" (not moved
 *   yet; "reason" is the named code), "left-by-choice" (the user chose to start without it),
 *   "changed-after-move" (an older player wrote to it after the move; "record" names the record
 *   of the move; nk_memstick_mark_changed_after_move sets it, and sets "moved" back once no such
 *   save is left to bring in) or "not-a-slot" (not a game's save folder, left as it is). Slot names are unique
 *   without ASCII case ("ulus99999" and "ULUS99999" are one folder on NTFS and APFS), and each is
 *   a name every platform can make: none of < > : " / \ | ? * or a control byte, no trailing dot
 *   or space, and no Windows device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or without an
 *   extension).
 * - Any change to what a version-1 reader must understand bumps "schema_version". A version-1
 *   reader ignores members it does not know, so a later version-1 writer may only add members a
 *   version-1 reader can safely skip.
 *
 * The record follows the rule of every versioned per-user file (nk_user_data_schema.h), with one
 * difference: a damaged record is never replaced, because the stick's state cannot be known
 * without it.
 * - A newer schema_version is refused by name, SAVES_LAYOUT_NEWER: no game starts and nothing in
 *   <saves> is changed, so returning to the newer player finds everything as it was.
 * - A record that cannot be opened or read (another program holds it, a read error) is
 *   SAVES_LAYOUT_IO and is never replaced: its version is unknown.
 * - No record beside a stick (only <saves>/Memory Stick was copied here, or the record is lost) is
 *   SAVES_LAYOUT_RECORD_MISSING: the stick holds saves this folder cannot account for, so no game
 *   starts and the old per-game folders are not used in their place. The same goes when both are
 *   gone, but the first move's journal says that it put a stick in place. Without either, no
 *   record means only that the move has never run.
 * - A record that says "ready" without its stick (the folder was moved or renamed) is
 *   SAVES_LAYOUT_STICK_MISSING: the saves are somewhere else, so no game starts, nothing makes an
 *   empty stick in their place, and the old per-game folders are not used either.
 * - A record that is read whole but is not a valid version-1 record (empty, not JSON, a member
 *   out of range, larger than NK_MEMSTICK_LAYOUT_MAX_BYTES) is SAVES_LAYOUT_DAMAGED: it is kept
 *   and never replaced, and no game starts. Nothing rebuilds it on its own.
 * - nk_memstick_layout_write checks the record on the disk first and replaces only a valid
 *   version-1 record or none. It writes a temporary sibling, flushes it to the disk, renames it
 *   into place and syncs <saves>. The caller holds the stick lock, so there is one writer.
 *
 * The layout API names paths and reads and writes the record. The collision-copy API below
 * prepares one save folder for first migration. Neither API starts a game.
 *
 * The claims record, <saves>/.nakagawa-claims/<DISC_ID>.json, says which names one game used on
 * the stick. The runtime writes it while the game runs (SR_SAVES_CLAIMS names the file); the
 * ownership reader below reads it. Names only, never save contents:
 *
 *   {
 *     "schema_version": 1,
 *     "disc_id": "ULUS99999",
 *     "game_names": ["ULUS99999", "NKSAVE"],
 *     "paths": ["PSP/COMMON/NKSETTINGS.BIN"],
 *     "save_folders": ["NKOLDSAVE00"]
 *   }
 *
 * - "disc_id" is the file's own name without ".json"; a record that names another is damaged.
 * - "game_names" are the gameName strings of saves the game wrote: a savedata mode that writes,
 *   and a write that succeeded. A name the game only read, listed or sized is never recorded,
 *   so a game never owns another game's save by reading it (#3375 review finding 11).
 * - "paths" are the files the game created on ms0: outside PSP/SAVEDATA, relative to the stick,
 *   with '/'. Opening a file that already exists adds nothing. When the game renames one of
 *   them, or a folder above it, the new name replaces the old one.
 * - "save_folders", which only a record that needs it has, are whole PSP/SAVEDATA names, never
 *   beginnings of one. A restore of the game's own backup adds each save it put back that no rule
 *   gives to any library game, and the path of any other such unit to "paths" (#5918). A Nakagawa
 *   from before this list ignores it, and drops it when it next writes the record: those saves
 *   then belong to no game again.
 * - Every name is 1 to NK_MEMSTICK_CLAIMS_*_MAX_BYTES of printable ASCII with no '/', '\' or ':',
 *   a path's components are never empty, "." or "..", and each list is unique without ASCII case.
 *   The record holds at most NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES game names,
 *   NK_MEMSTICK_CLAIMS_MAX_PATHS paths and NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS save folders, in at
 *   most NK_MEMSTICK_CLAIMS_MAX_BYTES bytes.
 * - It follows the layout record's rules: a newer schema_version is SAVES_CLAIMS_NEWER, anything
 *   else that is not a valid version-1 record is SAVES_CLAIMS_DAMAGED, and neither is ever
 *   replaced. A write goes through a temporary sibling and a rename.
 *
 * The ownership reader says which units of a READY stick belong to which library game, by the
 * approved rules (#2744) and no others: (a) the first move's plan copied the unit from the game's
 * old folder, or a Bring In receipt of one of the game's old folders says Bring In put that
 * PSP/SAVEDATA folder on the stick, (b) a PSP/SAVEDATA name begins with the game's disc ID,
 * (c) a PSP/SAVEDATA name begins with one of the game names in the game's claims record or is one
 * of its save folders, or the unit holds a path that record lists, (d) the PSP/GAME folder belongs
 * to the homebrew game's program, in any of its versions (nk_pbp_homebrew_stick_owner).
 *
 * The Saves page works on a READY stick through this reader (player_state.h): Back up and
 * Restore take a game's own and shared units, Remove deletes only its own, and every write holds
 * the stick lock. */

#ifndef NK_MEMSTICK_LAYOUT_H
#define NK_MEMSTICK_LAYOUT_H

#include "nk_platform.h"
#include "nk_types.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NK_MEMSTICK_LAYOUT_SCHEMA_VERSION 1
#define NK_MEMSTICK_LAYOUT_KIND "shared-memory-stick"

/* What the shared stick holds, for all games together: the limit the runtime refuses a write past
   (src/rt/hle_io.c, "The Memory Stick card") and the Saves page shows (#5716). Each file takes
   whole clusters. */
#define NK_MEMSTICK_CLUSTERS 1048576u   /* 32 GiB (#5615) */
#define NK_MEMSTICK_CLUSTER_BYTES 32768u

/* The names in <saves> that belong to the layout. */
#define NK_MEMSTICK_STICK_NAME "Memory Stick"
#define NK_MEMSTICK_STAGING_NAME "Memory Stick.moving"
#define NK_MEMSTICK_RECORD_NAME "nakagawa-saves.json"
#define NK_MEMSTICK_RECORD_TEMP_NAME "nakagawa-saves.json.tmp"
#define NK_MEMSTICK_MIGRATION_NAME ".nakagawa-migration"
#define NK_MEMSTICK_KEPT_COPIES_NAME "Kept copies"
#define NK_MEMSTICK_LOCK_NAME ".nakagawa-stick.lock"
#define NK_MEMSTICK_OWNER_NAME ".nakagawa-stick.owner"
#define NK_MEMSTICK_CLAIMS_NAME ".nakagawa-claims"
#define NK_MEMSTICK_INSTALL_NAME ".nakagawa-install"

/* The bounds a record is held to, far above any library's: a larger file, or one with more
   sources, is damaged. */
#define NK_MEMSTICK_LAYOUT_MAX_BYTES (16u * 1024u * 1024u)
#define NK_MEMSTICK_LAYOUT_MAX_SOURCES 16384u
/* Bytes, the terminating NUL not counted. A slot is a folder name, which on NTFS and APFS can be
   255 UTF-16 units, up to 765 bytes of UTF-8. */
#define NK_MEMSTICK_SLOT_MAX_BYTES 1020u
#define NK_MEMSTICK_RECORD_PATH_MAX_BYTES 1100u
#define NK_MEMSTICK_REASON_MAX_BYTES 63u
#define NK_MEMSTICK_WRITTEN_BY_MAX_BYTES 63u

typedef enum {
    NK_MEMSTICK_LAYOUT_OK = 0,
    /* There is no record and no stick: the move has never run on this saves folder. */
    NK_MEMSTICK_LAYOUT_ABSENT,
    /* SAVES_LAYOUT_NEWER: a later player wrote the record. */
    NK_MEMSTICK_LAYOUT_NEWER,
    /* SAVES_LAYOUT_DAMAGED: read whole, but not a valid record. */
    NK_MEMSTICK_LAYOUT_DAMAGED,
    /* SAVES_LAYOUT_IO: the record could not be read or written, or memory ran out. */
    NK_MEMSTICK_LAYOUT_IO,
    /* SAVES_LAYOUT_INVALID: the caller passed a layout or name this module refuses. */
    NK_MEMSTICK_LAYOUT_INVALID,
    /* SAVES_LAYOUT_RECORD_MISSING: a stick is or was there, but its record is not. */
    NK_MEMSTICK_LAYOUT_RECORD_MISSING,
    /* SAVES_LAYOUT_STICK_MISSING: the record says the stick is ready, but it is not there. */
    NK_MEMSTICK_LAYOUT_STICK_MISSING
} NkMemstickLayoutResult;

typedef enum {
    NK_MEMSTICK_COLLISION_COPIED = 0,      /* distinct whole units, both preserved */
    NK_MEMSTICK_COLLISION_IDENTICAL,      /* one equivalent whole unit is enough */
    NK_MEMSTICK_COLLISION_INVALID,        /* incompatible names or the same legacy slot */
    NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED, /* no readable moving record, or active stick exists */
    NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE,
    NK_MEMSTICK_COLLISION_SOURCE_CHANGING,
    NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT,
    NK_MEMSTICK_COLLISION_COPY_MISMATCH,
    NK_MEMSTICK_COLLISION_JOURNAL_MISSING,
    NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED,
    NK_MEMSTICK_COLLISION_IO,
    NK_MEMSTICK_COLLISION_STICK_IN_USE,
    /* A path the operation would create or publish is longer than this system's file
     * APIs accept (MAX_PATH on Windows without long paths) or than NK_MAX_PATH. It is
     * found before anything is written. */
    NK_MEMSTICK_COLLISION_PATH_TOO_LONG,
    /* nk_memstick_savedata_bring_in only: the stick's lock file cannot be opened or locked, and
     * nobody holds it. Its code is the one a start gives, SAVES_LAYOUT_IO. */
    NK_MEMSTICK_COLLISION_LOCK_IO,
    /* nk_memstick_savedata_bring_in_watched only: its step callback stopped it, and nothing was
     * brought in. */
    NK_MEMSTICK_COLLISION_STOPPED
} NkMemstickCollisionResult;

/* Copy one colliding PSP/SAVEDATA folder from two legacy slots during first migration.
 * The caller holds the stick lock and passes the already selected winner first. A valid
 * moving layout record is required and the shared stick must not exist yet. The slot
 * and save names are single components, with distinct slots and equivalent save names
 * under ASCII case folding. Legacy units are read-only. The winner goes to the staged
 * stick and a differing loser to Kept copies/<loser_slot>/PSP/SAVEDATA using its own
 * spelling. An existing complete, equivalent output can be reused on retry. A different
 * output is never replaced. Callers still own election, the journal and stick promotion.
 * PATH_TOO_LONG: a folder or file either output would create, in its scratch copy or at
 * Memory Stick.moving/PSP/SAVEDATA/<save>/... or Kept copies/<slot>/PSP/SAVEDATA/<save>/...,
 * would pass the platform limit; neither output is written. */
NkMemstickCollisionResult nk_memstick_copy_save_collision(const char *saves_root,
                                                          const char *winner_slot,
                                                          const char *winner_name,
                                                          const char *loser_slot,
                                                          const char *loser_name);

/* The caller supplies legacy slot names from its game catalog and recognized old
 * slots. disc_id is an optional actual PSP disc ID, even when slot is a title
 * alias. The planner never guesses eligibility from an unrelated folder name. */
typedef struct {
    const char *slot;
    const char *disc_id;
} NkMemstickPlanInput;

typedef enum {
    NK_MEMSTICK_PLAN_STAGE = 0,
    NK_MEMSTICK_PLAN_KEEP = 1,
    NK_MEMSTICK_PLAN_DEDUPLICATE = 2
} NkMemstickPlanDecision;

typedef enum {
    NK_MEMSTICK_UNIT_TREE = 0,
    NK_MEMSTICK_UNIT_FILE = 1
} NkMemstickUnitKind;

typedef struct {
    char slot[NK_MAX_PATH];
    char parent[NK_MAX_PATH]; /* relative to the old stick, with forward slashes */
    char name[NK_MAX_PATH];
    uint8_t digest[32];
    NkMemstickUnitKind kind;
    bool seeded_homebrew;
    NkMemstickPlanDecision decision;
    /* Index of the stored equivalent version. A materialized version refers to itself. */
    size_t copy_of;
    /* The latest write of any file in it, as the scan that read it saw it. has_written is false
     * for an empty folder and for a unit read from a journal, which keeps no time. */
    NkFileWriteTime written;
    bool has_written;
} NkMemstickPlanUnit;

typedef enum {
    NK_MEMSTICK_PLAN_SOURCE_READABLE = 0,
    NK_MEMSTICK_PLAN_SOURCE_ABSENT = 1,
    NK_MEMSTICK_PLAN_SOURCE_UNREADABLE = 2
} NkMemstickPlanSourceStatus;

typedef struct {
    char slot[NK_MAX_PATH];
    NkMemstickPlanSourceStatus status;
} NkMemstickPlanSource;

typedef struct {
    NkMemstickPlanUnit *units;
    size_t unit_count;
    NkMemstickPlanSource *sources;
    size_t source_count;
    bool active_stick_present;
    bool complete_legacy_scope;
    bool includes_stock_discovery;
} NkMemstickSavePlan;

/* Verified PSP/GAME ownership from the stock homebrew seed reader. */
typedef struct {
    const char *slot;
    const char *folder;
} NkMemstickHomebrewOwner;

/* Read-only first-migration plan for whole PSP/SAVEDATA folders. Entries group by
 * ASCII-folded save name. Each group's first row goes to staging. The rest are
 * differing versions for Kept copies or rows naming their equivalent copy.
 * Prefer a matching disc ID prefix, then the latest member write time, then the
 * folded slot name. Empty folders have no write time. Sources are ordered by
 * folded slot name and refused sources contribute no units. The active stick is
 * kept separate from legacy candidates and only its presence is reported. On
 * failure out is empty. Free a successful plan before reusing it. */
bool nk_memstick_plan_savedata(const char *saves_root, const NkMemstickPlanInput *inputs,
                               size_t input_count, NkMemstickSavePlan *out);
/* Full legacy migration also collects whole PSP/GAME folders and individual
 * loose files anywhere else. An owned PSP/GAME folder takes priority over an
 * unclaimed version so it cannot silently start another program. A folder takes
 * priority over a loose file of the same path in another source, however new: the
 * folder goes to staging and every version of the file to Kept copies. When
 * the folder is not one unit but has rows below it, the file's path has no staging row. */
bool nk_memstick_plan_legacy(const char *saves_root, const NkMemstickPlanInput *inputs,
                             size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                             size_t homebrew_count, NkMemstickSavePlan *out);
/* Also find stock-form disc and content keys on disk, including a game removed
 * from the library, plus the legacy unidentified slot. The supplied inputs add
 * recognized title aliases and their disc ownership. */
bool nk_memstick_plan_stock_legacy(const char *saves_root, const NkMemstickPlanInput *inputs,
                                   size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                                   size_t homebrew_count, NkMemstickSavePlan *out);
void nk_memstick_save_plan_free(NkMemstickSavePlan *plan);

/* Apply the group starting with first_unit. The caller holds the stick lock and
 * supplies its original plan. Validate its source fingerprints before copying.
 * The existing moving-record and no-active-stick guards still apply. Refuse
 * plans with unreadable sources until the controller resolves those sources.
 * PATH_TOO_LONG: a folder or file some version of the group would create, in its scratch
 * copy or at Memory Stick.moving/<parent>/<name>/... or Kept copies/<slot>/<parent>/<name>/...,
 * would pass the platform limit; no version of the group is written. */
NkMemstickCollisionResult nk_memstick_replay_savedata(const char *saves_root,
                                                      const NkMemstickSavePlan *plan,
                                                      size_t first_unit);

/* Freeze an immutable per-stick plan under .nakagawa-migration/psp-savedata in MOVING,
 * before making a staged copy. Repeating begin with the same plan is safe.
 * plan.json carries schema 2, its scope, source slots and statuses, and the
 * ordered unit records (source slot, relative path, kind, SHA-256, ownership
 * and replay decision).
 * progress.json binds the first unfinished row to the plan's SHA-256.
 * Resume opens that plan from disk, verifies the sources and any checkpointed
 * outputs, and commits progress only after a complete group's verified copy.
 * max_groups limits new work per call (0 means all remaining groups).
 * The caller holds the stick lock for both operations. COPIED means success.
 * Only a successful resume sets *complete, which covers this plan's scope.
 * The outer layout remains MOVING. Neither operation promotes the stick.
 * PATH_TOO_LONG from begin: a journal file, a source record or a folder or file of some
 * unit's copy (as for nk_memstick_replay_savedata) would pass the platform limit; the
 * journal is not written. nk_memstick_prepare_shared and nk_memstick_open_shared name it
 * SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG before writing the first layout record. */
NkMemstickCollisionResult nk_memstick_savedata_move_begin(const char *saves_root,
                                                          const NkMemstickSavePlan *plan);
NkMemstickCollisionResult nk_memstick_savedata_move_resume(const char *saves_root,
                                                           size_t max_groups,
                                                           bool *complete);

/* Resume in steps, for progress and Cancel between groups, with one full check for the whole
 * run instead of one a step (#3511). The caller holds the stick lock from open to close, and
 * promotes with nk_memstick_prepare_shared, which reads every old folder and copy again.
 * open loads the frozen plan and its log and verifies nothing. The first step verifies all old
 * folders and all copies the log counts as done, so a run trusts nothing an earlier one left.
 * Later steps compare the names, sizes and times of the old folders with those seen before that
 * check, and read the folders again when any differs: every step of a move with a few dozen
 * saves, about 32 times over a larger one, and always after the last group. Each save is still
 * verified before and after its copy, and each copy is read back. A step that fails makes the
 * next one verify everything again. */
typedef struct NkMemstickMoveRun NkMemstickMoveRun;
NkMemstickCollisionResult nk_memstick_savedata_move_run_open(const char *saves_root,
                                                             NkMemstickMoveRun **out);
/* The groups done and all of them, as nk_memstick_savedata_move_progress counts them. */
void nk_memstick_savedata_move_run_progress(const NkMemstickMoveRun *run, size_t *groups_done,
                                            size_t *groups_total);
NkMemstickCollisionResult nk_memstick_savedata_move_run_step(NkMemstickMoveRun *run,
                                                             size_t max_groups, bool *complete);
void nk_memstick_savedata_move_run_close(NkMemstickMoveRun *run);

/* Inspect one title's legacy PSP/SAVEDATA folders in a READY layout. This only
 * reads. COPIED with an empty unit name means there is nothing to bring in.
 * A present unit is the next offer, or the last confirmed offer if interrupted.
 * Its decision describes the destination: STAGE means a new slot on the active
 * stick, KEEP means a complete legacy copy outside it, and DEDUPLICATE means
 * the same bytes already exist. The initial PSP/SAVEDATA plan supplies the
 * original fingerprints for sources recorded as moved. */
NkMemstickCollisionResult nk_memstick_savedata_bring_in_offer(const char *saves_root,
                                                             const char *slot,
                                                             NkMemstickPlanUnit *unit);

/* Acquire the stick lock, verify the selected offer, and apply it without
 * replacing any files. An immutable completion receipt identifies that legacy
 * version. A retry verifies any output before completing a confirmed intent, which then no
 * longer needs the old folder.
 * PATH_TOO_LONG (BRING_IN_PATH_TOO_LONG): a journal or output path of this unit,
 * such as Kept copies/<slot>/Bring In/<generation>/PSP/SAVEDATA/<save>/<file>, would
 * pass the platform limit; nothing is written. The offer above reports the same code
 * when the journal folder, the intent or the receipt path itself cannot be named (with a
 * nine-character slot such as TEST00003, a saves folder of NK_MAX_PATH - 109 or longer where
 * the host limit is NK_MAX_PATH; a longer slot, which the journal folder carries, moves the
 * threshold in by its extra characters). */
NkMemstickCollisionResult nk_memstick_savedata_bring_in(const char *saves_root,
                                                       const char *slot,
                                                       const NkMemstickPlanUnit *offer);
/* The same on a worker that is shown and can be stopped. It reads whole save folders several
 * times, and at its end it can wait up to three seconds for a program that has a new file open
 * (nk_rename_wait_utf8), so it never belongs on a UI thread. `step` is asked before each entry and
 * each block of a file: `done` of `total` bytes, with total 0 while the old folder is looked
 * through before the copy. False stops it: STOPPED, with nothing left at the save's place. Once
 * the whole copy is at its place it is not asked again, and the Bring In ends. After a stop, a
 * full disk or a source that goes away or changes in the middle, no part of the save, no intent
 * and no empty folder made for it stays. */
typedef struct {
    bool (*step)(void *context, uint64_t done, uint64_t total);
    void *context;
} NkMemstickBringWatch;
NkMemstickCollisionResult nk_memstick_savedata_bring_in_watched(const char *saves_root,
                                                               const char *slot,
                                                               const NkMemstickPlanUnit *offer,
                                                               const NkMemstickBringWatch *watch);
const char *nk_memstick_bring_in_result_code(NkMemstickCollisionResult result);

/* When the offered save and the shared stick's save of the same name were last written, in
 * Unix seconds, so the Bring In question can say which is the later one (#4585). *stick_at is 0
 * when the stick has no save of that name. Reads only. */
NkMemstickCollisionResult nk_memstick_bring_in_times(const char *saves_root,
                                                     const NkMemstickPlanUnit *offer,
                                                     int64_t *offered_at, int64_t *stick_at);
/* The offer and its two dates in one look, which reads every byte of the old folder's saves: for a
 * worker. `watch` (NULL for none) is asked before each entry and each block, with a total of 0;
 * once it says false the look is STOPPED and holds no answer. */
typedef struct {
    NkMemstickCollisionResult result; /* as nk_memstick_savedata_bring_in_offer, or STOPPED */
    NkMemstickPlanUnit offer;
    bool dated;                       /* offered_at and stick_at were read */
    int64_t offered_at, stick_at;
} NkMemstickBringLook;
NkMemstickCollisionResult nk_memstick_bring_in_look(const char *saves_root, const char *slot,
                                                    const NkMemstickBringWatch *watch,
                                                    NkMemstickBringLook *look);

/* An old per-game folder that an older Nakagawa (v0.0.1 to v0.0.4, which still save there)
 * wrote to after the first move (#4585). */
typedef struct {
    char slot[NK_MAX_PATH];
    char name[NK_MAX_PATH]; /* the latest such save, PSP/SAVEDATA/<name> */
    int64_t saved_at;       /* when it was last written, in Unix seconds */
    size_t count;           /* how many such saves the folder holds */
} NkMemstickChangedSource;

/* Every folder of a READY layout whose status is "moved" or "changed-after-move", and every
 * folder in <saves> that has a game's name and that the layout does not list (a game first
 * played in an older Nakagawa after the move), that holds a save written after the move: a
 * PSP/SAVEDATA folder the move did not copy (its bytes are in no unit of the frozen plan) and
 * Bring In has not taken (no receipt), whose latest file is newer than the move (the older write
 * time of the file the source's "record" names, which the move writes once, and of the
 * promotion's marker; for a folder the layout does not list, the marker's). Other bytes with an
 * older time, or a newer time on bytes the move copied, are not such a save. Reads only. COPIED
 * with *out (free it) and *count set, possibly to none; LAYOUT_BLOCKED when there is no READY
 * stick; any other result names what could not be read, with *out empty. *record_current, when
 * given, says whether the record's statuses already match: false means
 * nk_memstick_mark_changed_after_move would change it. A folder the layout does not list is
 * never recorded there, and one that cannot be read is passed over and named on stderr
 * (OLDER_SAVES_FOLDER_SKIPPED): it hides no other folder's save. */
NkMemstickCollisionResult nk_memstick_find_changed_after_move(const char *saves_root,
                                                              NkMemstickChangedSource **out,
                                                              size_t *count,
                                                              bool *record_current);
/* The same look for one folder, or one that can be stopped. `slot`, when not NULL, is the only
 * old folder read, matched without ASCII case; *record_current then speaks for that folder alone,
 * so never pass the finding to nk_memstick_mark_changed_after_move. `stop`, when not NULL, is
 * asked before each folder, each entry and each block of a file: once it says true the look ends
 * with a refusal and nothing in *out, and the caller, which stopped it, knows that this is no
 * answer. A single-slot look reports an unreadable folder even when made after the move.
 * For a full look, `passed_over` receives the number of such folders skipped, if requested.
 * A NULL look is nk_memstick_find_changed_after_move. */
typedef struct {
    const char *slot;
    bool (*stop)(void *context);
    void *context;
    size_t *passed_over;
} NkMemstickChangedLook;
NkMemstickCollisionResult nk_memstick_look_changed_after_move(const char *saves_root,
                                                              const NkMemstickChangedLook *look,
                                                              NkMemstickChangedSource **out,
                                                              size_t *count,
                                                              bool *record_current);
/* Write the finding into the layout record, with the caller holding the stick lock: each
 * "moved" or "changed-after-move" source is "changed-after-move" when `changed` lists its slot
 * and "moved" otherwise, with its record kept. Nothing is written when no status changes, and
 * no save is moved or deleted. NK_MEMSTICK_LAYOUT_INVALID when the stick is not READY. */
NkMemstickLayoutResult nk_memstick_mark_changed_after_move(const char *saves_root,
                                                           const NkMemstickChangedSource *changed,
                                                           size_t count, char *err,
                                                           size_t err_size);

/* Open, finish or recover the full first migration with the stick lock held.
 * A missing immutable plan needs a complete legacy plan from the caller.
 * Passing NULL asks to open or resume existing state without making a plan.
 * written_by is the player's version, as in nk_memstick_layout_init. It is used
 * only when this call writes the first layout record and may be NULL otherwise.
 * An unfinished move is tidied first (#5944): an entry of Memory Stick.moving or of a kept copy
 * that the plan does not have, such as a file manager's desktop.ini, is renamed into a
 * .nakagawa-migration/set-aside-<UTC stamp>[-n]/ folder at the same relative path, and a unit-
 * folder of a copy that was cut off is deleted when all it holds is still in an old folder. A
 * file the plan has is never touched, and one that differs is still refused.
 * On success only the READY shared stick may be handed to a game. A package
 * launch with no SR_MEMSTICK calls this through nk_launch_start (#2744). */
typedef enum {
    NK_MEMSTICK_SHARED_READY,
    NK_MEMSTICK_SHARED_NEEDS_PLAN,
    NK_MEMSTICK_SHARED_REFUSED,
    /* nk_memstick_open_shared only: the plan is frozen and groups remain to copy. */
    NK_MEMSTICK_SHARED_MOVING
} NkMemstickSharedResult;
NkMemstickSharedResult nk_memstick_prepare_shared(const char *saves_root,
                                                   const NkMemstickSavePlan *initial,
                                                   const char *written_by,
                                                   char *err, size_t err_size);
/* The step-wise first move: nk_memstick_prepare_shared up to the frozen plan, without copying.
 * MOVING then means the caller copies in bounded steps (nk_memstick_savedata_move_run_step)
 * and calls nk_memstick_prepare_shared once the copy is complete, which verifies and promotes
 * the stick. A stick already renamed into place is promoted here, so READY needs no copy. */
NkMemstickSharedResult nk_memstick_open_shared(const char *saves_root,
                                                const NkMemstickSavePlan *initial,
                                                const char *written_by,
                                                char *err, size_t err_size);
/* How far the frozen first-move plan is: the groups (one unit name each, with its kept
 * versions) committed by the progress log, and all of them. Reads only. COPIED on success. */
NkMemstickCollisionResult nk_memstick_savedata_move_progress(const char *saves_root,
                                                             size_t *groups_done,
                                                             size_t *groups_total);

/* "Start without these saves" (#2744): record each named old folder of <saves> as
 * left-by-choice, before the first move's plan is frozen, with the caller holding the stick
 * lock. `reason` is the named code the move refused it with. Each slot's record,
 * .nakagawa-migration/left-by-choice/<slot>.json, keeps the folder's fingerprint: its tree
 * digest, or "unreadable" or "absent" when it has none. With no layout record a MOVING one is
 * written, by `written_by`. The folders themselves are never changed.
 *
 * The stock planner (nk_memstick_plan_stock_legacy) leaves out a left-by-choice folder whose
 * fingerprint still matches, so the next launch does not ask again, and plans one that
 * changed, so it asks again if the folder still cannot move. A frozen plan's own rescans leave
 * out every left-by-choice folder it does not list. Bring In offers such a folder's saves on a
 * READY stick (nk_memstick_savedata_bring_in_offer), so the choice can be undone.
 * NK_MEMSTICK_LAYOUT_INVALID when the plan is already frozen (plan.json is there), the stick is
 * READY or a slot is not a folder name the record can hold. */
NkMemstickLayoutResult nk_memstick_leave_out_sources(const char *saves_root,
                                                     const char *const *slots, size_t count,
                                                     const char *reason, const char *written_by,
                                                     char *err, size_t err_size);

/* Set an unfinished first move aside, with the caller holding the stick lock. Before
 * promotion (a MOVING record and no Memory Stick folder) everything the move wrote is a copy:
 * the staged stick, its frozen plan and progress log (.nakagawa-migration/psp-savedata), and
 * its Kept copies (Restore, Add a save and Bring In write there only on a READY stick). Each
 * that exists is renamed, never deleted, into .nakagawa-migration/set-aside-<UTC stamp>[-n]/,
 * whose name goes to `name` (when given). The layout record and the left-by-choice records
 * stay, and the old folders are never touched, so the next plan starts from them as they are.
 * OK with an empty name when there was nothing to set aside; NK_MEMSTICK_LAYOUT_INVALID once
 * the stick is in place.
 *
 * The set-aside is one step that a stop cannot split: it first writes the folder's name to
 * .nakagawa-migration/set-aside.pending, then renames, then removes that marker. While the
 * marker is there, a call finishes that set-aside into the folder the marker names instead of
 * starting another, and nk_memstick_open_shared and nk_memstick_prepare_shared finish it before
 * anything else (#2744: a stop between the renames left a journal whose copies were gone, which
 * every later start refused). A marker that names no set-aside folder is
 * NK_MEMSTICK_LAYOUT_DAMAGED, named MIGRATION_JOURNAL_DAMAGED. */
NkMemstickLayoutResult nk_memstick_savedata_move_set_aside(const char *saves_root, char *name,
                                                           size_t name_size, char *err,
                                                           size_t err_size);

/* True while a set-aside that was stopped part way has its marker (above). Reads only. */
bool nk_memstick_savedata_move_set_aside_pending(const char *saves_root);

#if defined(NK_SAVES_TEST_SEAMS)
/* Test builds only: the next set-aside stops, as a process ended there would, once `renames`
 * of its renames are done (3: after the last, before the marker is removed). -1 turns it off. */
void nk_memstick_test_stop_set_aside_after(int renames);
/* Test builds only: the bytes of save files read since the last call, for every hash and copy
   of a unit (#3511). */
uint64_t nk_memstick_test_take_payload_bytes(void);
#endif

/* The frozen first-move plan, and the same old folders scanned again now, as the copy's own
 * check scans them: for naming the folders that changed or cannot be read since the plan was
 * frozen. Reads only. COPIED with both plans filled (free each); otherwise neither is. */
NkMemstickCollisionResult nk_memstick_savedata_move_rescan(const char *saves_root,
                                                           NkMemstickSavePlan *frozen,
                                                           NkMemstickSavePlan *now);

/* A save the first move found in two old folders with different bytes: the copy of
 * `stick_slot` is on the stick, and the copy of `kept_slot` is in
 * Kept copies/<store_slot>/<path>. store_slot is kept_slot, or the other old folder whose equal
 * version was kept for both. */
typedef struct {
    char path[NK_MAX_PATH];        /* relative to the stick, with '/': "PSP/SAVEDATA/COMMON01" */
    char stick_slot[NK_MAX_PATH];
    char kept_slot[NK_MAX_PATH];
    char store_slot[NK_MAX_PATH];
} NkMemstickKeptCopy;

/* Every such save of the first move, in plan order, from its frozen plan, which stays after
 * promotion. Reads only. COPIED with *out (free it) and *count set, possibly to none;
 * JOURNAL_MISSING when there was no first move. */
NkMemstickCollisionResult nk_memstick_first_move_kept(const char *saves_root,
                                                      NkMemstickKeptCopy **out, size_t *count);

typedef enum {
    NK_MEMSTICK_STATE_MOVING = 0,
    NK_MEMSTICK_STATE_READY
} NkMemstickState;

typedef enum {
    NK_MEMSTICK_SOURCE_MOVED = 0,
    NK_MEMSTICK_SOURCE_PENDING,
    NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE,
    NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE,
    NK_MEMSTICK_SOURCE_NOT_A_SLOT
} NkMemstickSourceStatus;

/* One folder directly in <saves>. The strings are owned by the layout; record and reason are ""
   when absent. */
typedef struct {
    char *slot;
    NkMemstickSourceStatus status;
    char *record;
    char *reason;
} NkMemstickSource;

typedef struct {
    int schema_version;
    NkMemstickState state;
    char written_by[NK_MEMSTICK_WRITTEN_BY_MAX_BYTES + 1u];
    NkMemstickSource *sources;
    size_t source_count;
    size_t source_capacity;
} NkMemstickLayout;

/* Every path of the layout for one saves folder, absolute when saves is. */
typedef struct {
    char saves[NK_MAX_PATH];
    char stick[NK_MAX_PATH];
    char staging[NK_MAX_PATH];
    char record[NK_MAX_PATH];
    char record_temp[NK_MAX_PATH];
    char migration[NK_MAX_PATH];
    char kept_copies[NK_MAX_PATH];
    char lock[NK_MAX_PATH];
    char owner[NK_MAX_PATH];
    char claims[NK_MAX_PATH];
} NkMemstickPaths;

typedef struct {
    char hash[65];
    size_t groups, folders, skipped, kept, choices, index;
    char slot[NK_MAX_PATH], name[NK_MAX_PATH];
    const char *error_code;
} NkMemstickMoveReview;

typedef struct {
    char live[NK_MAX_PATH], scratch[NK_MAX_PATH], copy[NK_MAX_PATH];
} NkMemstickReplacement;

/* Under the stick lock, read the promoted plan. With a previous review, remove
   verified originals or stage the selected save for the player's recorded swap. */
bool nk_memstick_review_move(const NkMemstickPaths *paths, NkMemstickMoveReview *review,
                             bool remove_old, NkMemstickReplacement *swap);

/* The named code of a result ("SAVES_LAYOUT_NEWER", ...), never NULL. */
const char *nk_memstick_layout_result_code(NkMemstickLayoutResult result);
/* The record's spelling of a state or status ("moving", "changed-after-move", ...), never NULL. */
const char *nk_memstick_state_name(NkMemstickState state);
const char *nk_memstick_source_status_name(NkMemstickSourceStatus status);

/* Fill *out for the saves folder `saves_root`. False, with *out cleared, when saves_root is empty
   or a path does not fit. */
bool nk_memstick_layout_paths(const char *saves_root, NkMemstickPaths *out);
/* The same for this process's saves folder (NK_PATH_SAVES: the platform's, the portable folder's
   or --user-data-root's), resolved without creating anything. */
bool nk_memstick_layout_resolve_paths(NkMemstickPaths *out);
/* Whether `name`, an entry directly in <saves>, is one of the layout's own names above, compared
   without ASCII case as a case-insensitive file system would. Such an entry is never an old
   per-game folder. */
bool nk_memstick_layout_is_reserved_name(const char *name);

/* An empty version-1 layout in `state`, written by `written_by` (the player's version). False,
   leaving *layout empty, when written_by is not 1 to 63 printable ASCII characters. */
bool nk_memstick_layout_init(NkMemstickLayout *layout, NkMemstickState state,
                             const char *written_by);
/* Release the sources and clear *layout. NULL and a cleared layout are left alone. */
void nk_memstick_layout_free(NkMemstickLayout *layout);
/* The source named `slot` (exact bytes), or NULL. */
const NkMemstickSource *nk_memstick_layout_find_source(const NkMemstickLayout *layout,
                                                       const char *slot);
/* Add the source `slot`, or replace it when the layout has it, keeping its place. `record` and
   `reason` may be NULL or "". Refused with NK_MEMSTICK_LAYOUT_INVALID when a name is out of range
   or the status lacks what it needs ("moved" and "changed-after-move" need a record, "pending"
   needs a reason, "not-a-slot" takes no record), or when `slot` is an existing slot in another
   ASCII case, except a "left-by-choice" one, which `slot` replaces with its own spelling;
   NK_MEMSTICK_LAYOUT_IO when memory runs out. A refusal leaves the layout as it
   was. */
NkMemstickLayoutResult nk_memstick_layout_put_source(NkMemstickLayout *layout, const char *slot,
                                                     NkMemstickSourceStatus status,
                                                     const char *record, const char *reason,
                                                     char *err, size_t err_size);

/* Parse a record's text into *out (cleared first; left empty unless NK_MEMSTICK_LAYOUT_OK).
   NK_MEMSTICK_LAYOUT_NEWER for an integer schema_version above this build's, whatever else the
   text holds; NK_MEMSTICK_LAYOUT_DAMAGED for anything else that is not a valid version-1 record.
   `err` names the defect. */
NkMemstickLayoutResult nk_memstick_layout_parse(const char *text, size_t length,
                                                NkMemstickLayout *out,
                                                char *err, size_t err_size);
/* The record's text for *layout, in a buffer the caller frees. NK_MEMSTICK_LAYOUT_INVALID for a
   layout parse would refuse, NK_MEMSTICK_LAYOUT_IO when memory runs out. */
NkMemstickLayoutResult nk_memstick_layout_format(const NkMemstickLayout *layout,
                                                 char **out_text, size_t *out_length,
                                                 char *err, size_t err_size);

/* Read <saves_root>/nakagawa-saves.json into *out, as the rules above say. `err` names the code
   and the file. *out is left empty unless NK_MEMSTICK_LAYOUT_OK. */
NkMemstickLayoutResult nk_memstick_layout_read(const char *saves_root, NkMemstickLayout *out,
                                               char *err, size_t err_size);
/* Replace <saves_root>/nakagawa-saves.json with *layout, as the rules above say. The record on
   the disk is left exactly as it was unless NK_MEMSTICK_LAYOUT_OK: NEWER, DAMAGED and IO name the
   record that stopped the write. The one exception is an IO result whose message says the record
   was replaced but <saves> could not be synced afterwards: the new record is in place, and a power
   loss before the system writes the folder may bring back the old one. */
NkMemstickLayoutResult nk_memstick_layout_write(const char *saves_root,
                                                const NkMemstickLayout *layout,
                                                char *err, size_t err_size);

/* For a refusal with SAVES_LAYOUT_IO: whether it is because this account may not read the record,
   or not open or make the lock file, as when the saves folder or what is in it belongs to somebody
   else (#5988). The player then has to look at that folder. False while somebody holds the lock. */
bool nk_memstick_saves_denied(const NkMemstickPaths *paths);

/* ---- The claims record (see the top of this file) ---- */

#define NK_MEMSTICK_CLAIMS_SCHEMA_VERSION 1
#define NK_MEMSTICK_CLAIMS_MAX_BYTES (2u * 1024u * 1024u)
#define NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES 256u
#define NK_MEMSTICK_CLAIMS_MAX_PATHS 1024u
#define NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS 1024u
/* Bytes, the terminating NUL not counted: a game name and the disc ID, then a whole path. */
#define NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES 63u
#define NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES 512u

typedef enum {
    NK_MEMSTICK_CLAIMS_OK = 0,
    /* SAVES_CLAIMS_ABSENT: there is no record; the game has not run on the shared stick. */
    NK_MEMSTICK_CLAIMS_ABSENT,
    /* SAVES_CLAIMS_NEWER: a later Nakagawa wrote the record. */
    NK_MEMSTICK_CLAIMS_NEWER,
    /* SAVES_CLAIMS_DAMAGED: read whole, but not a valid record for this file. */
    NK_MEMSTICK_CLAIMS_DAMAGED,
    /* SAVES_CLAIMS_IO: the record could not be read or written, or memory ran out. */
    NK_MEMSTICK_CLAIMS_IO,
    /* SAVES_CLAIMS_NAME_REFUSED: a name the record cannot hold. */
    NK_MEMSTICK_CLAIMS_INVALID,
    /* SAVES_CLAIMS_FULL: the list already holds as many entries as a record may. */
    NK_MEMSTICK_CLAIMS_FULL
} NkMemstickClaimsResult;

/* One game's claims. The strings are owned by the record. */
typedef struct {
    char disc_id[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u];
    char **game_names;
    size_t game_name_count;
    char **paths;
    size_t path_count;
    char **save_folders;
    size_t save_folder_count;
} NkMemstickClaims;

/* The named code of a result ("SAVES_CLAIMS_DAMAGED", ...), never NULL. */
const char *nk_memstick_claims_result_code(NkMemstickClaimsResult result);
/* Whether the record can hold `name` as a game name, a disc ID (also a file name every platform
   can make) or a stick path. */
bool nk_memstick_claims_game_name_valid(const char *name);
bool nk_memstick_claims_disc_id_valid(const char *disc_id);
bool nk_memstick_claims_path_valid(const char *path);
/* The disc ID a record file is named for: `path`'s last component without ".json". False, with
   out empty, when that is not a valid disc ID. */
bool nk_memstick_claims_disc_id_of(const char *path,
                                   char out[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u]);
/* <saves_root>/.nakagawa-claims/<disc_id>.json. False, with out empty, when it does not fit or
   disc_id is not valid. */
bool nk_memstick_claims_file(const char *saves_root, const char *disc_id, char out[NK_MAX_PATH]);

/* An empty record for disc_id. False, leaving *claims empty, for an invalid disc ID. */
bool nk_memstick_claims_init(NkMemstickClaims *claims, const char *disc_id);
/* Release the lists and clear *claims. NULL and a cleared record are left alone. */
void nk_memstick_claims_free(NkMemstickClaims *claims);
/* Add a game name, a path or a whole PSP/SAVEDATA name. OK sets *added: false when the list
   already has it (ASCII case aside). INVALID for a name the record cannot hold (and a path under PSP/SAVEDATA), FULL at the
   list's bound, IO when memory runs out. Only OK with *added true changes the record. */
NkMemstickClaimsResult nk_memstick_claims_add_game_name(NkMemstickClaims *claims,
                                                        const char *name, bool *added);
NkMemstickClaimsResult nk_memstick_claims_add_path(NkMemstickClaims *claims, const char *path,
                                                   bool *added);
NkMemstickClaimsResult nk_memstick_claims_add_save_folder(NkMemstickClaims *claims,
                                                          const char *name, bool *added);
/* What the stick had at `from`, a file or a folder, is now at `to`. A listed path at or below
   `from` becomes the one at or below `to`; one that `to` already lists, or that now lies under
   PSP/SAVEDATA (it belongs to a save there), only leaves. A path that is not listed adds nothing,
   and a listed `to` stays. INVALID when a new path is one the record cannot hold: the old one
   leaves all the same. IO when memory runs out. *changed says whether the record changed,
   whatever the result. */
NkMemstickClaimsResult nk_memstick_claims_rename_path(NkMemstickClaims *claims, const char *from,
                                                      const char *to, bool *changed);
/* Parse a record's text into *out (left empty unless OK): NEWER for an integer schema_version
   above this build's, DAMAGED for anything else that is not a valid version-1 record. */
NkMemstickClaimsResult nk_memstick_claims_parse(const char *text, size_t length,
                                                NkMemstickClaims *out, char *err,
                                                size_t err_size);
/* The record's text, in a buffer the caller frees. INVALID for a record parse would refuse. */
NkMemstickClaimsResult nk_memstick_claims_format(const NkMemstickClaims *claims, char **out_text,
                                                 size_t *out_length);
/* Read the record file `path`: ABSENT when there is none, DAMAGED when it is a folder, larger
   than the bound, not a valid record, or names another disc ID than its file name; IO when it
   cannot be read. *out is left empty unless OK. */
NkMemstickClaimsResult nk_memstick_claims_read_file(const char *path, NkMemstickClaims *out,
                                                    char *err, size_t err_size);
/* Replace the record file `path` with *claims, whose disc ID must be the file's. The file on the
   disk decides first: only a valid version-1 record or none is replaced, so NEWER and DAMAGED
   leave it exactly as it was. The folder that holds it is made when its own parent exists. The
   text goes to "<path>.tmp", is flushed and renamed over the record. IO puts the failing step's
   error number in *os_error (EIO when the system gave none). */
NkMemstickClaimsResult nk_memstick_claims_write_file(const char *path,
                                                     const NkMemstickClaims *claims,
                                                     int *os_error);

/* ---- Ownership of a READY stick's units ---- */

/* One library game. Every list may be empty. */
typedef struct {
    /* Its claims record, .nakagawa-claims/<claims_id>.json (rule c): the disc ID the launcher
       names SR_SAVES_CLAIMS after. NULL or "" when it has none. */
    const char *claims_id;
    /* Its PSP disc ID (rule b), or NULL or "". */
    const char *disc_id;
    /* Its old per-game folders in <saves> (rule a): disc ID, title ID or homebrew key. */
    const char *const *slots;
    size_t slot_count;
    /* The PSP/GAME folders that are its homebrew program's (rule d), as
       nk_pbp_homebrew_stick_owner verified them. Two versions of one program list the same. */
    const char *const *homebrew_folders;
    size_t homebrew_folder_count;
} NkMemstickOwnerGame;

typedef enum {
    NK_MEMSTICK_OWNER_OWN = 0,   /* only this game claims it */
    NK_MEMSTICK_OWNER_SHARED,    /* this game and another library game claim it */
    /* Only this game uses it, but it was on the stick with the same bytes before the game's own
       copy was brought in: another game, one no longer in the library too, may have made it. It is in
       this game's backup, and a removal never deletes it. */
    NK_MEMSTICK_OWNER_USED,
    NK_MEMSTICK_OWNER_UNCLAIMED  /* no library game claims it */
} NkMemstickOwnerClass;

/* Which rules give a unit to the queried game. */
#define NK_MEMSTICK_RULE_PLAN 1u        /* (a) */
#define NK_MEMSTICK_RULE_DISC_PREFIX 2u /* (b) */
#define NK_MEMSTICK_RULE_CLAIMS 4u      /* (c) */
#define NK_MEMSTICK_RULE_HOMEBREW 8u    /* (d) */
#define NK_MEMSTICK_RULE_SAME 16u       /* Bring In found the game's save already on the stick */

/* One unit, as the first move compares them: a PSP/SAVEDATA/<name> folder, a PSP/GAME/<folder>,
   or any other single file. */
typedef struct {
    char path[NK_MAX_PATH]; /* relative to the stick, with '/', in the stick's own spelling */
    NkMemstickUnitKind kind;
    NkMemstickOwnerClass owner;
    unsigned rules;         /* NK_MEMSTICK_RULE_* for the queried game; 0 when unclaimed */
} NkMemstickOwnedUnit;

typedef struct {
    /* The queried game's units, own and shared, in stick order. */
    NkMemstickOwnedUnit *units;
    size_t unit_count;
    /* The units no library game claims. */
    NkMemstickOwnedUnit *unclaimed;
    size_t unclaimed_count;
    /* The game's names: its disc ID, then each game name its claims record lists, unique
       without ASCII case. A save whose name begins with none of them is not this game's by
       rule (b) or (c). */
    char **names;
    size_t name_count;
    /* The game's claims record names at least one save. Without it (a game built before the
       record existed never writes one), an unclaimed save may be this game's all the same. */
    bool names_recorded;
    /* Entries that are no units: a link or another thing that is no plain file or folder, a name
       the first move refuses ("notes."), every one of the names that differ only in ASCII case,
       and a path too long to record. In stick order: the queried game's by the rules above (its
       saves are then not whole) and the ones no game claims (rules 0); another game's are not
       listed. The path is text to show, not a path to open. */
    NkMemstickOwnedUnit *left_out;
    size_t left_out_count;
} NkMemstickGameUnits;

typedef enum {
    NK_MEMSTICK_OWNERSHIP_OK = 0,
    NK_MEMSTICK_OWNERSHIP_INVALID,            /* SAVES_OWNERSHIP_INVALID: the caller's input */
    NK_MEMSTICK_OWNERSHIP_NOT_READY,          /* SAVES_STICK_NOT_READY: no READY layout and stick */
    NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE,    /* MIGRATION_PLAN_UNREADABLE */
    NK_MEMSTICK_OWNERSHIP_CLAIMS_NEWER,       /* SAVES_CLAIMS_NEWER */
    NK_MEMSTICK_OWNERSHIP_CLAIMS_DAMAGED,     /* SAVES_CLAIMS_DAMAGED */
    NK_MEMSTICK_OWNERSHIP_CLAIMS_UNREADABLE,  /* SAVES_CLAIMS_IO */
    NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE,   /* SAVES_STICK_UNREADABLE */
    NK_MEMSTICK_OWNERSHIP_IO                  /* SAVES_OWNERSHIP_IO: memory ran out */
} NkMemstickOwnershipResult;

/* The named code of a result, never NULL. */
const char *nk_memstick_ownership_result_code(NkMemstickOwnershipResult result);

/* Classify the units of the READY stick in saves_root for games[game] among the library's
   `games`. Only reads. Anything that could hide an owner is a refusal, never "no owner": a claims
   record of any library game that is newer, damaged or unreadable, a .nakagawa-claims that is
   not a plain folder, a plan that is missing or unreadable, and a stick folder that cannot be
   listed or an odd entry in place of PSP, PSP/SAVEDATA or PSP/GAME each return their code, with
   `err` naming it and the game's claims ID or the entry, and leave *out empty. Any other odd
   entry only goes to left_out. Free a successful result before reusing it. */
NkMemstickOwnershipResult nk_memstick_read_game_units(const char *saves_root,
                                                      const NkMemstickOwnerGame *games,
                                                      size_t game_count, size_t game,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size);
/* The same, asking `look` (NULL for none; its slot is not used) before each game's record, each receipt
   and each entry it lists. Once it says true the reading ends with a refusal that is no answer. */
NkMemstickOwnershipResult nk_memstick_look_game_units(const char *saves_root,
                                                      const NkMemstickOwnerGame *games,
                                                      size_t game_count, size_t game,
                                                      const NkMemstickChangedLook *look,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size);
/* The units of a game's own old folder, all its own, listed like a stick's; a folder that isn't there
   has none. Asks `look` before each entry. Only reads. */
NkMemstickOwnershipResult nk_memstick_look_own_folder(const char *folder,
                                                      const NkMemstickChangedLook *look,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size);
void nk_memstick_game_units_free(NkMemstickGameUnits *units);

#ifdef __cplusplus
}
#endif

#endif /* NK_MEMSTICK_LAYOUT_H */
