/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* A unit that defines NK_PLATFORM_IDENTITY_ONLY before including this header gets the application's
 * identity block at its end (#3395) and nothing else. src/rt/recomp.h does, so the runtime and the
 * generated code read NK_APP_NAME without this header's declarations and inline functions; a unit
 * that uses those includes this header itself, so they stay where its own include puts them. */
#ifndef NK_PLATFORM_IDENTITY_ONLY
#ifndef NK_PLATFORM_H
#define NK_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A runtime with no child processes must not even include spawn.h. */
#ifndef NK_HAS_SPAWN
#if defined(__3DS__) || defined(NK_NEWLIB_DATA)
#define NK_HAS_SPAWN 0
#else
#define NK_HAS_SPAWN 1
#endif
#endif

/* Standardized structured data directory categories */
typedef enum {
    NK_PATH_CONFIG,  /* User preferences & settings */
    NK_PATH_DATA,    /* Game library, manifests, installed assets */
    NK_PATH_CACHE,   /* Recompilation cache, shaders */
    NK_PATH_LOGS,    /* Runtime and application logs */
    NK_PATH_SAVES    /* PSP Memory Stick save data (ms0/PSP/SAVEDATA) */
} NkPathType;

/* 64-bit file seek and tell portable across Win32, Linux, and macOS */
int nk_fseek64(FILE *f, int64_t offset, int whence);
int64_t nk_ftell64(FILE *f);

/* UTF-8 file primitives. A per-user profile directory holding non-ASCII
 * characters (an accented given name, a Japanese user name) is a legal path
 * that the narrow CRT reinterprets in the active ANSI code page, so the
 * file opens, removals and renames the player and the shared core make on
 * user-data and install paths go through these, or through an equivalent
 * wide-character open local to a translation unit that is built without this
 * platform layer. The shared nk_fopen_utf8 implementation lives in
 * nk_shared_helpers.c, which the player, runtime and tools link. Code that
 * opens such a path must not use the narrow fopen/remove/rename on Win32.
 * Win32 converts strictly (invalid UTF-8 fails rather than opening a path
 * where the bad bytes became U+FFFD); POSIX file names are already UTF-8 bytes,
 * so these are the plain system calls.
 *
 * nk_remove_utf8 removes a FILE only: it fails on a directory on every host
 * (DeleteFileW cannot remove one; POSIX uses unlink rather than remove). One
 * difference remains by design of the host: a read-only file is removed on
 * POSIX but fails on Win32 until the caller clears the attribute, so callers
 * must not depend on removing read-only files. */
FILE *nk_fopen_utf8(const char *path, const char *mode);
int nk_remove_utf8(const char *path);
int nk_rename_utf8(const char *from, const char *to);
/* Move `from` to `to` only while `to` does not exist, so an entry someone else put at `to`
 * (a player's edited image, say) is never replaced, even one made between a check and the move.
 * Returns 0 when moved, 1 when `to` already exists (`from` is left where it is), -1 on any other
 * failure. Win32: MoveFileExW without MOVEFILE_REPLACE_EXISTING. POSIX: link() and then unlink()
 * of `from`; on a file system without hard links, Linux's renameat2 with RENAME_NOREPLACE or
 * macOS's renamex_np with RENAME_EXCL; with neither a file's move is refused (-1), never done by
 * a rename that could replace. A directory is then moved by rename(), which can only take the
 * place of an empty directory. */
int nk_rename_noreplace_utf8(const char *from, const char *to);
/* The same move for a folder that only Nakagawa writes, while the caller holds the lock every
 * Nakagawa takes to write there (the stick lock). A file system that has neither hard links nor a
 * no-replace rename (some shared folders of virtual machines, some FUSE file systems) says so for
 * both; a file is then moved by rename() after a check that `to` is not there. The lock is what
 * keeps `to` from appearing in between, so never call this without it. After any other error the
 * move is refused (-1). Win32: the same as nk_rename_noreplace_utf8. */
int nk_rename_noreplace_locked_utf8(const char *from, const char *to);

/* The same move for a finished folder. On Windows a folder cannot be moved while any program has
 * a file in it open, as a virus scanner has for a moment after it was written, so the move is
 * tried again for up to three seconds (#5571). Not for the UI thread. Elsewhere an open file
 * blocks no move, and it is tried once. */
int nk_rename_wait_utf8(const char *from, const char *to);
/* The same wait for a move that replaces a file at `to`, as nk_rename_utf8 does: Windows refuses
 * it also while a program has the old or the new file open (#5900). It replaces what is there when
 * the wait ends, so never use it where something else could have come to `to` meanwhile. */
int nk_replace_wait_utf8(const char *from, const char *to);
/* What several moves in a row may wait, all together: each takes from it what it waited, and with
 * nothing left a move is tried once. */
typedef struct {
    uint32_t left_ms;
    bool also_when_closing;   /* nk_platform_end_move_waits doesn't end it */
} NkMoveWait;
/* nk_rename_noreplace_locked_utf8, waiting as above within `wait`. The caller holds that lock. */
int nk_rename_locked_within_utf8(const char *from, const char *to, NkMoveWait *wait);
/* nk_replace_wait_utf8 within `wait`. */
int nk_replace_within_utf8(const char *from, const char *to, NkMoveWait *wait);
/* The launcher closes: every wait of these moves ends after one more try, on any thread, and later
 * ones try once. `end` is false only in a test. */
void nk_platform_end_move_waits(bool end);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test seams: whether a program holds `from` or `to` at `now_ms`, on every host. With it set the
 * waits run on a clock of their own, which only their pauses move, so a test takes no time. */
extern bool (*g_nk_platform_test_move_held)(const char *from, const char *to, uint64_t now_ms);
extern uint64_t g_nk_platform_test_move_clock_ms;
#endif

/* Filesystem and path utilities (all paths in UTF-8) */
char nk_platform_path_separator(void);
/* The separator between entries of a PATH-style list: ';' on Windows, ':' elsewhere. */
char nk_platform_path_list_separator(void);
/* Whether the host compares file names without regard to case: true on Windows
   (NTFS folds case) and macOS (APFS and HFS+ do by default), false on other POSIX
   hosts, whose realpath() names are compared byte for byte. */
bool nk_platform_paths_fold_case(void);
/* Orders two UTF-8 file names the way the host's file system matches them, so 0 means
   the host opens both as one file. Win32: the UTF-16 names compared ordinally with case
   ignored through the system's upper-case table (CompareStringOrdinal), so two names
   that differ only in case, or that are different UTF-8 for one UTF-16 text, order
   equal; macOS: the Unicode names with case ignored (CFStringCompare); other POSIX:
   the bytes (strcmp). Returns <0, 0 or >0, one consistent order fit for
   sorting. On Win32 a name that is not valid UTF-8 or has NK_PLATFORM_FILE_NAME_UNITS
   UTF-16 units or more is ordered by its bytes after every name that converts; a name
   shorter than NK_PLATFORM_FILE_NAME_UNITS UTF-8 bytes always converts when valid. */
#define NK_PLATFORM_FILE_NAME_UNITS 4096u
int nk_platform_compare_file_names(const char *a, const char *b);
bool nk_platform_file_exists(const char *path);
bool nk_platform_dir_exists(const char *path);
/* False for a missing folder, and for one the system denies this process to list, enter or change:
 * on Android a folder copied over USB belongs to another user. Any other failure of the question
 * says nothing about whose it is, so it is no denial. Win32 has no such folder modes. */
bool nk_platform_dir_usable(const char *path);
/* True only when the OS says the name does not exist: ENOENT or ENOTDIR on POSIX, and
 * ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND on Win32. Any other failure (access denied, an
 * unreadable parent) is not missing, so a caller about to delete a name must not take it for
 * gone. An entry of any kind, a directory included, is not missing. Win32 gives the same two
 * errors for a path over MAX_PATH that is there, so such a path is asked for in the extended
 * form (#6040). */
bool nk_platform_path_missing(const char *path);
/* Inspect the final component without following links or junctions. Callers
 * checking a relative path must inspect its parents first. MISSING is the
 * nk_platform_path_missing answer; any other failed lookup (access denied, a name
 * the file system refuses, a lost device) is UNKNOWN. A FILE fills *size. */
typedef enum {
    NK_ENTRY_UNKNOWN, NK_ENTRY_MISSING, NK_ENTRY_OTHER, NK_ENTRY_DIRECTORY, NK_ENTRY_FILE
} NkEntryKind;
NkEntryKind nk_platform_inspect_entry(const char *path, uint64_t *size);
/* The same answer for what a link or junction at the final component names: a link
 * whose target is gone is MISSING, and a link is never OTHER here. */
NkEntryKind nk_platform_inspect_target(const char *path, uint64_t *size);

/* Call fn(name, ctx) for each regular file directly inside dir (names in UTF-8,
 * unsorted; subdirectories are skipped). Stops early when fn returns false.
 * Returns false when dir cannot be opened, or when the listing stops on a read
 * error part way: then fn has seen only some of the files. */
typedef bool (*NkDirFileFn)(const char *name, void *ctx);
bool nk_platform_list_files(const char *dir, NkDirFileFn fn, void *ctx);
/* Call fn(name, is_dir, ctx) for each regular file and each directory directly
 * inside dir (names in UTF-8, unsorted, hidden names included; "." and ".." are
 * not entries). A symlink, junction or other reparse point is neither and is
 * skipped, so a walk built on this never leaves the tree it starts in. Stops
 * early when fn returns false. Returns false when dir cannot be opened. */
typedef bool (*NkDirEntryFn)(const char *name, bool is_dir, void *ctx);
bool nk_platform_list_dir(const char *dir, NkDirEntryFn fn, void *ctx);
/* nk_platform_list_dir for a caller that must account for every entry, such as
 * a backup. *skipped (required) counts what nk_platform_list_dir leaves out
 * without saying so: a symlink, junction or other reparse point (a cloud
 * placeholder file among them), a file a cloud service keeps off this
 * computer, any other entry that is neither a regular file nor a directory, an
 * entry whose details cannot be read, and a name or path too long for this
 * build. Unlike nk_platform_list_dir it also returns false when the listing
 * stops on a read error part way. */
bool nk_platform_list_dir_counted(const char *dir, NkDirEntryFn fn, void *ctx,
                                  size_t *skipped);
/* A strict walk that reports skipped names without following or opening their
 * entries. An unrepresentable name fails the listing, and either callback can
 * stop it early by returning false. */
bool nk_platform_list_dir_report_skipped(const char *dir, NkDirEntryFn fn,
                                        NkDirFileFn skipped_name, void *ctx);
/* One entry of nk_platform_list_dir_sized, read from the listing itself. */
typedef enum { NK_DIR_ENTRY_FILE, NK_DIR_ENTRY_DIR, NK_DIR_ENTRY_LINK } NkDirEntryKind;
typedef struct {
    const char *name;
    NkDirEntryKind kind;
    /* A file's length, or a link's own length, never its target's. 0 for a directory. */
    uint64_t bytes;
    /* A file's identity, the same under each of its hard links: the volume serial
       number and file ID on Win32, st_dev and st_ino on POSIX. All zero when the
       file system gives none. */
    uint64_t volume, id_high, id_low;
    /* A file's number of names (hard links) on its volume: st_nlink on POSIX. 0 on
       Win32, whose listing does not carry it. */
    uint32_t links;
    /* When a file was last written and last changed in any way, in the file system's own
       units: only good for telling whether they differ from an earlier listing's. */
    uint64_t written, changed;
} NkDirSizedEntry;
typedef bool (*NkDirSizedFn)(const NkDirSizedEntry *entry, void *ctx);
/* nk_platform_list_dir_report_skipped for a walk that adds up sizes, with no call
   per file. A symlink or a junction is a NK_DIR_ENTRY_LINK, never followed; any
   other reparse point, a cloud file not on this computer, any other kind of
   entry and, unlike that walk, a name with no UTF-8 form go to skipped_name
   (required). */
bool nk_platform_list_dir_sized(const char *dir, NkDirSizedFn fn, NkDirFileFn skipped_name,
                                void *ctx);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test builds only: from now on, listing any folder of this name stops with a read error after
 * its first entry. NULL turns it off. */
void nk_platform_test_break_listing(const char *folder_name);
#endif
/* Flush f's buffered bytes and have the operating system put them on the disk
 * (fflush, then FlushFileBuffers or fsync). False when either fails, or when an earlier write
 * or flush of f did. */
bool nk_platform_sync_file(FILE *f);
/* Fill out with n bytes from the operating system's random source (rand_s, which uses
 * RtlGenRandom, on Win32; /dev/urandom on POSIX). False when the source cannot be read. */
bool nk_platform_random_bytes(void *out, size_t n);
/* Put dir's own entries (names added, renamed or removed in it) on the disk:
 * fsync on the directory on POSIX, where a file system that cannot sync a
 * directory (EINVAL, ENOSYS, ENOTSUP) counts as done. FlushFileBuffers on the directory's handle
 * on Win32, where a file system that has no such flush counts as done too. */
bool nk_platform_sync_dir(const char *dir);
/* Call fn(root, ctx) for the root of each drive the computer has mounted that a user could
 * plug in or carry: on Win32 the root of every fixed or removable drive letter; on macOS each
 * folder in /Volumes; elsewhere each folder in /media, /media/<name>, /run/media/<name> and
 * /mnt. Network and optical drives are left out. Stops early when fn returns false. Nothing is
 * opened or read here; on Win32, a drive with no medium does not raise a system dialog while fn
 * runs. */
void nk_platform_list_drive_roots(NkDirFileFn fn, void *ctx);
/* What kind of storage a folder is on (nk_platform_volume_info). */
typedef enum {
    /* A disk inside this computer: Win32 DRIVE_FIXED or DRIVE_RAMDISK. */
    NK_VOLUME_FIXED = 0,
    /* Win32 DRIVE_REMOVABLE: a USB stick, or a card (SD, Memory Stick) in a reader. */
    NK_VOLUME_REMOVABLE,
    /* Win32 DRIVE_REMOTE: a network share or a mapped network drive. */
    NK_VOLUME_REMOTE,
    /* A CD or DVD drive, or a drive whose type Windows could not tell. */
    NK_VOLUME_OTHER,
    /* This host does not tell removable or network storage apart (POSIX). */
    NK_VOLUME_NOT_CHECKED
} NkVolumeKind;
/* For the existing file or folder at `path`: where it really is (nk_platform_real_path, so a
 * symlink, junction or subst drive is followed to its target) in `resolved`, the kind of volume
 * that is on, and whether it is the top folder of that volume. Win32: the volume is the one
 * GetVolumePathNameW names for the resolved path (a drive root, a share root, or a folder
 * another volume is mounted on), its kind comes from GetDriveTypeW, the same query the drive
 * scan makes, and an empty card reader raises no system dialog. POSIX: the kind is
 * NK_VOLUME_NOT_CHECKED, and a folder is a volume's top folder when it is "/" or a mount point
 * (its device differs from its parent's and, on Linux, the mount table names it, so a btrfs
 * subvolume inside a drive is an ordinary folder). False, with nothing set, when the path does
 * not exist or cannot be resolved. */
bool nk_platform_volume_info(const char *path, NkVolumeKind *kind, bool *is_volume_root,
                             char *resolved, size_t resolved_size);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test seam, Win32 only: the listing levels that give file IDs fail, as on a drive without them. */
void nk_platform_test_set_no_file_ids(bool refuse);
/* Test seam, POSIX only: `path` counts as on another device than its parent, and the mount table
 * is read from `mount_table` (NULL: the system's). NULL for both turns it off. */
void nk_platform_test_set_other_device(const char *path, const char *mount_table);
#endif
/* The space the regular files under path take (path itself when it is a file):
 * each file once, however many names (hard links) it has there (#4557). Built on
 * nk_platform_list_dir_sized, so the sizes come from the listing. A symlink,
 * junction or other reparse point is not followed and counts as nothing, and so
 * does an entry the listing cannot size. A top-level child of path named
 * skip_child (NULL for none) is left out. A missing path is 0 bytes and true;
 * false means a part could not be read. */
bool nk_platform_tree_size(const char *path, const char *skip_child, uint64_t *out_bytes);
/* One name of a file, met by nk_platform_tree_tally. */
typedef struct {
    uint64_t volume, id_high, id_low; /* as NkDirSizedEntry; all zero: no identity */
    uint64_t bytes;
    uint32_t links; /* the file's names on its volume; 0 when not asked for or not known */
    uint32_t walk;
} NkTreeName;
/* The files under one or more trees, each walk tagged by the caller. Start it
 * zeroed; free it with nk_platform_tree_tally_free. */
typedef struct {
    /* Set before the first walk to learn each file's number of names too, so that
       nk_platform_tree_tally_files can tell a file that also has a name outside
       the walks. The POSIX listing carries it; Win32 opens each file for it, and a
       file it cannot open keeps 0 (not known) and still counts, instead of failing
       the walk. */
    bool want_links;
    /* Set before the first walk to be able to end one: asked at each file, and true
       fails the walk (#5531). */
    bool (*stop)(void *ctx);
    void *stop_ctx;
    /* Every name met: what a copy of the trees writes, links not kept. */
    /* Every name met: what a copy of the trees writes, links not kept. A walk that would
       take it past 64 bits fails. */
    uint64_t name_bytes;
    /* Entries the listings could not size (skipped_name of nk_platform_list_dir_sized). */
    size_t unsized;
    NkTreeName *names;
    size_t count, capacity;
} NkTreeTally;
/* Adds the regular files under path (path itself when it is a file, which then
 * has an identity and a number of names only with want_links), as nk_platform_tree_size walks them, tagged walk (below 32).
 * A missing path adds nothing and is true. False when a part could not be read;
 * nothing of this walk is kept then. */
bool nk_platform_tree_tally(NkTreeTally *tally, const char *path, const char *skip_child,
                            uint32_t walk);
/* Called once per file the walks met: its bytes, the walks that met one of its
 * names (bit 1u << walk), and whether they met every name it has (true when its
 * number of names is not known). */
typedef void (*NkTreeFileFn)(uint64_t bytes, uint32_t walks, bool every_name, void *ctx);
/* Calls fn for each file of tally (it sorts the names it holds). */
void nk_platform_tree_tally_files(NkTreeTally *tally, NkTreeFileFn fn, void *ctx);
void nk_platform_tree_tally_free(NkTreeTally *tally);
/* Delete path and everything under it, without following a symlink, junction or
 * other reparse point: the link itself is removed, never its target. A
 * top-level child named skip_child (NULL for none) is kept, and then so is
 * path. A missing path is already gone: true. */
bool nk_platform_remove_tree(const char *path, const char *skip_child);
/* Asked after each file, link or folder nk_platform_remove_tree_steps deleted;
 * false stops the removal there. */
typedef bool (*NkRemoveStepFn)(void *ctx);
/* nk_platform_remove_tree with a step (NULL for none). False too when a step
 * stopped it: what is left can be removed by another call (#5531). */
bool nk_platform_remove_tree_steps(const char *path, const char *skip_child,
                                   NkRemoveStepFn step, void *ctx);
/* Remove the directory at path only when it is empty: one call the host refuses
 * for a directory that holds anything, so an entry another program adds at the
 * same moment is never removed (Win32 RemoveDirectoryW, POSIX rmdir). False when
 * it is not empty, missing, not a directory or cannot be removed. */
bool nk_platform_remove_empty_dir(const char *path);
int64_t nk_platform_get_file_size(const char *path);
/* Bytes this user can still write on the volume holding `path`, an existing file or
 * directory. False, leaving *available alone, when the volume cannot be asked. */
bool nk_platform_available_disk_bytes(const char *path, uint64_t *available);
/* Where a request to stay awake stands: there is none, or nothing took it; nobody answered yet; or
 * it holds. */
typedef enum { NK_AWAKE_NO = 0, NK_AWAKE_ASKING, NK_AWAKE_YES } NkAwake;
/* Ask the system not to sleep by itself (on), or take that back (off). The display may still go
 * dark. Never waits for an answer. While it says NK_AWAKE_ASKING, ask again now and then: the
 * request is the same one. Once NK_AWAKE_NO was the answer, the next "on" is a new request. An "off"
 * may come at any time, also before the answer, and says NK_AWAKE_YES only when the system refused
 * to take the request back.
 * Win32 ties the request to the calling thread, so one thread that outlives the request makes all
 * calls. Linux asks the desktop (GNOME's session manager, or the request Plasma and Xfce share),
 * else logind, on a thread of its own, and no answer in ten seconds is a no. macOS takes a power
 * assertion. The request ends with this process on every host. Android always says yes: the app's
 * build service already holds the processor awake. */
NkAwake nk_platform_keep_awake(bool on);
#ifdef NK_PLAYER_STATE_TEST_SEAMS
/* Test seams, which nk_platform_posix.c alone has: the function `name` of a system library, in
 * place of the real one, either host's request on any POSIX host, how long an answer may take, and
 * whether Linux's thread still has something to do or to hold. */
extern void *(*g_nk_platform_test_awake_symbol)(const char *library, const char *name);
extern int g_nk_platform_test_awake_answer_ms;
NkAwake nk_platform_test_keep_awake(bool mac, bool on);
bool nk_platform_test_awake_busy(void);
#endif
/* Create a directory and its missing parents. False when it is not there afterwards; the OS
 * error (nk_platform_last_os_error) is then the one that stopped it. */
bool nk_platform_mkdir_p(const char *dir_path);
/* Create a directory tree and private files for user-owned source material.
 * POSIX uses owner-only permissions and refuses a final symlink; Win32 uses
 * the user's application-data ACLs through the wide-character backend. A mode
 * with 'x' ("wbx") creates the file only when nothing is at `path` yet, under
 * any name the host gives it (on Win32 an 8.3 short name or a case-folded
 * spelling among them): NULL with errno EEXIST otherwise, never a truncation. */
bool nk_platform_mkdir_p_private(const char *dir_path);
/* Create a single private directory at `dir_path` only when nothing is at `dir_path` yet.
 * The parent directory must already exist. POSIX uses owner-only permissions (0700) and
 * refuses any existing entry (a symlink included); Win32 uses CreateDirectoryW.
 * Returns 0 when created, 1 when an entry already exists at `dir_path`, -1 on any other
 * failure. */
int nk_platform_mkdir_exclusive_private(const char *dir_path);
FILE *nk_platform_fopen_private(const char *path, const char *mode);

/* The operating system's name and version for a User-Agent's system part, such as
 * "Windows 10.0.26100" or "Linux 6.8.0-45-generic": printable ASCII without parentheses. False,
 * with out empty, when neither can be read or out is too small. */
bool nk_platform_os_description(char *out, size_t out_size);

/* Per-user OS credential storage. Secrets are never written to a settings or other plain file.
 * Unsupported platforms return false and do not provide a file fallback. */
bool nk_platform_credential_store_available(void);
bool nk_platform_credential_read(const char *target, char *username, size_t username_size,
                                char *secret, size_t secret_size);
bool nk_platform_credential_write(const char *target, const char *username, const char *secret);
bool nk_platform_credential_delete(const char *target);

/* A local, per-launch view of the runtime's generic guest arena. The parent player creates it;
 * the runtime opens the named view and synchronizes once at its vblank boundary. Unsupported
 * platforms return false, leaving ordinary runtime memory allocation in use. */
#define NK_GUEST_MEMORY_CHANNEL_NAME_MAX 192u
#define NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES 4096u
/* The arena the player creates and the runtime adopts: guest physical [0, 0x0c000000). It is the
 * runtime's SR_GUEST_ARENA_SIZE (src/rt/recomp.h), which src/rt/gui.c asserts equal; the runtime
 * refuses a channel of any other size. */
#define NK_GUEST_MEMORY_ARENA_SIZE 0x0c000000u
#define NK_GUEST_MEMORY_NOTIFICATION_MAX 192u
/* The player's last messages kept for the runtime, which shows them one at a time. */
#define NK_GUEST_MEMORY_NOTIFICATION_RING 8u
typedef struct {
    volatile uint32_t owner_pid;
    volatile uint32_t notification_sequence;
    char notification[NK_GUEST_MEMORY_NOTIFICATION_MAX]; /* the newest, for older runtimes */
    /* NK_GUEST_MEMORY_NOTIFICATION_RING from a player that keeps the ring, else 0: message n is
     * in notification_ring[n % NK_GUEST_MEMORY_NOTIFICATION_RING]. */
    volatile uint32_t notification_ring_slots;
    char notification_ring[NK_GUEST_MEMORY_NOTIFICATION_RING][NK_GUEST_MEMORY_NOTIFICATION_MAX];
    volatile uint32_t runtime_pid; /* set by the runtime's open; 0 until a runtime opened it */
} NkGuestMemoryChannelControl;
typedef char nk_guest_memory_channel_control_fits
    [(sizeof(NkGuestMemoryChannelControl) <= NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES) ? 1 : -1];
typedef struct {
    void *mapping_handle;
    void *view;
    void *owner_process;
    NkGuestMemoryChannelControl *control;
    uint8_t *arena;
    size_t arena_size;
    void *frame_event;
    void *ack_event;
    void *stop_event;
    bool owner;
    char name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    /* Parent, once nk_platform_guest_memory_channel_serve started its thread. */
    void *service_thread;
    void (*service_frame)(void *context);
    void *service_context;
    volatile int32_t service_state;
} NkGuestMemoryChannel;
bool nk_platform_guest_memory_channel_create(NkGuestMemoryChannel *channel,
                                             const char *name, size_t arena_size);
bool nk_platform_guest_memory_channel_open(NkGuestMemoryChannel *channel,
                                           const char *name, size_t arena_size);
/* Parent: 1 for one guest vblank, 0 when stopped, -1 on an OS error. */
int nk_platform_guest_memory_channel_wait_frame(NkGuestMemoryChannel *channel);
/* Parent: releases the runtime after evaluating one vblank. */
bool nk_platform_guest_memory_channel_ack_frame(NkGuestMemoryChannel *channel);
/* Parent: serves the channel on a thread of its own, so the runtime never waits for the
 * caller's event loop (a modal box or a window being dragged stops that loop, and must not
 * stop the game). For each vblank the runtime publishes, frame(context) runs once on that
 * thread while the guest is paused on that vblank, and the vblank is then acknowledged. The
 * thread ends when the channel is stopped; nk_platform_guest_memory_channel_close waits for it,
 * so do not close while holding anything frame needs. The channel must stay where it is while
 * it is served. False when the thread cannot start or the platform has no channel. */
bool nk_platform_guest_memory_channel_serve(NkGuestMemoryChannel *channel,
                                            void (*frame)(void *context), void *context);
/* Parent: 1 while frames are served, 0 when serving never started or ended with a stop, -1 when
 * it ended on an OS error (the channel is then stopped, which releases the runtime). */
int nk_platform_guest_memory_channel_serving(NkGuestMemoryChannel *channel);
/* Parent: true once a runtime has opened the channel. A runtime that ignores it (built before
 * the channel, or without it) never does, so its frames will never arrive. */
bool nk_platform_guest_memory_channel_runtime_attached(const NkGuestMemoryChannel *channel);
/* Runtime: publishes one vblank and waits until the player acknowledges it or stops. */
bool nk_platform_guest_memory_channel_sync_vblank(NkGuestMemoryChannel *channel);
void nk_platform_guest_memory_channel_stop(NkGuestMemoryChannel *channel);
void nk_platform_guest_memory_channel_close(NkGuestMemoryChannel *channel);
/* Parent: queues one short message for the runtime. Runtime: reads the oldest it has not read
 * (seen_sequence, which starts at 0), one per call; when more than the ring holds arrived
 * unread, the oldest of them are passed over. A player that keeps no ring gives the newest only. */
bool nk_platform_guest_memory_channel_notify(NkGuestMemoryChannel *channel, const char *text);
bool nk_platform_guest_memory_channel_read_notification(NkGuestMemoryChannel *channel,
                                                        uint32_t *seen_sequence,
                                                        char *text, size_t text_size);
/* A RetroAchievements unlock (#1316) is the message this begins, followed by the achievement's
 * title, then a line feed and its points in decimal, then a line feed and its badge name (empty
 * when it has none): "Achievement unlocked: First Steps\n5\n00001". The title holds no line feed
 * (the bridge turns control characters into spaces), so the fields cannot run together. The
 * in-game toast captions it "RetroAchievements"; any other message keeps the caption
 * "Host notification". */
#define NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED "Achievement unlocked: "
/* A completed RetroAchievements set is the message this begins, followed by the game's title
 * (no line feed): "Set completed: Hot Shots Tennis". It is captioned "RetroAchievements" too. */
#define NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED "Set completed: "
/* The game's RetroAchievements set has loaded and its achievements are active: the message this
 * begins, followed by the game's title, then a line feed and the achievements this account has
 * unlocked, then a line feed and the achievements in the set, both in decimal:
 * "Set loaded: Hot Shots Tennis\n3\n20". RetroAchievements asks every client to tell the person
 * when achievements become active (rc_client integration guide, "Showing the game placard").
 * It is captioned "RetroAchievements" too. */
#define NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED "Set loaded: "
#define NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX 160u
#define NK_GUEST_MEMORY_NOTIFICATION_BADGE_MAX 8u
/* The text after `prefix` when text begins with it and goes on, else NULL. */
static inline const char *nk_guest_memory_notification_after(const char *text,
                                                             const char *prefix) {
    size_t i = 0u;
    while (text && prefix[i] && text[i] == prefix[i]) i++;
    return text && !prefix[i] && text[i] ? text + i : NULL;
}
static inline const char *nk_guest_memory_notification_caption(const char *text) {
    return nk_guest_memory_notification_after(text, NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED) ||
                   nk_guest_memory_notification_after(text,
                                                      NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED) ||
                   nk_guest_memory_notification_after(text,
                                                      NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED)
               ? "RetroAchievements"
               : "Host notification";
}

/* True, with the game's title in title (cut at a whole UTF-8 character to fit, and at a line
 * feed), for a completed-set message; false and "" for any other. */
static inline bool nk_guest_memory_notification_set_completed(const char *text, char *title,
                                                              size_t title_size) {
    const char *p =
        nk_guest_memory_notification_after(text, NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED);
    if (title && title_size) title[0] = '\0';
    if (!p || !title || title_size == 0u) return false;
    size_t n = 0u;
    while (p[n] && p[n] != '\n') n++;
    if (n >= title_size) {
        n = title_size - 1u;
        while (n > 0u && ((unsigned char)p[n] & 0xC0u) == 0x80u) n--; /* a whole character */
    }
    memcpy(title, p, n);
    title[n] = '\0';
    return n > 0u;
}

/* The file a badge picture is kept in, inside the player's badge folder (achievements-badges),
 * the same for the player that writes it and the runtime that reads it: "b", then the badge
 * name with each capital letter written as "_" and its small letter, then "-lock" for the
 * locked picture, then ".png" ("00001" -> "b00001.png", "A2b" locked -> "b_a2b-lock.png").
 * The name must be one to seven ASCII letters and digits; anything else gives false and "".
 * The leading "b" keeps every file off the Windows device names (CON, NUL, COM1, LPT1 and the
 * rest, which name a device even with an extension), and the mark before a capital letter
 * keeps names that differ only in case ("A2b", "a2B") in different files on a file system
 * that ignores case. */
#define NK_ACH_BADGE_FILE_MAX 32u
static inline bool nk_achievement_badge_file_name(const char *name, bool locked, char *out,
                                                  size_t out_size) {
    size_t used = 0u;
    size_t length = 0u;
    if (out && out_size) out[0] = '\0';
    if (!name || !out || out_size < NK_ACH_BADGE_FILE_MAX) return false;
    out[used++] = 'b';
    for (; name[length]; length++) {
        const char c = name[length];
        if (length >= NK_GUEST_MEMORY_NOTIFICATION_BADGE_MAX - 1u) {
            out[0] = '\0';
            return false;
        }
        if (c >= 'A' && c <= 'Z') {
            out[used++] = '_';
            out[used++] = (char)(c - 'A' + 'a');
        } else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) {
            out[used++] = c;
        } else {
            out[0] = '\0';
            return false;
        }
    }
    if (length == 0u) {
        out[0] = '\0';
        return false;
    }
    if (locked) {
        memcpy(out + used, "-lock", 5u);
        used += 5u;
    }
    memcpy(out + used, ".png", 5u); /* with its terminator: at most 1 + 14 + 5 + 4 + 1 bytes */
    return true;
}

/* An unlock message's fields. */
typedef struct NkGuestUnlockNotice {
    char title[NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX];
    uint32_t points;
    bool has_points;
    char badge[NK_GUEST_MEMORY_NOTIFICATION_BADGE_MAX]; /* letters and digits only, or "" */
} NkGuestUnlockNotice;

/* True, with out filled, for an unlock message (the caption "RetroAchievements"). A message with
 * no points line is an unlock with no points known; a badge name with anything but one to seven
 * ASCII letters and digits is left empty. */
static inline bool nk_guest_memory_notification_unlock(const char *text,
                                                       NkGuestUnlockNotice *out) {
    static const char unlocked[] = NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED;
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!text || strncmp(text, unlocked, sizeof unlocked - 1u) != 0 ||
        !text[sizeof unlocked - 1u])
        return false;
    const char *p = text + sizeof unlocked - 1u;
    size_t n = 0u;
    while (p[n] && p[n] != '\n') n++;
    if (n >= sizeof out->title) {
        n = sizeof out->title - 1u;
        while (n > 0u && ((unsigned char)p[n] & 0xC0u) == 0x80u) n--; /* a whole character */
    }
    memcpy(out->title, p, n);
    out->title[n] = '\0';
    p = strchr(p, '\n');
    if (!p) return true;
    p++;
    uint32_t points = 0u;
    size_t digits = 0u;
    while (p[digits] >= '0' && p[digits] <= '9' && digits < 9u)
        points = points * 10u + (uint32_t)(p[digits++] - '0');
    if (digits && (p[digits] == '\n' || !p[digits])) {
        out->points = points;
        out->has_points = true;
    }
    p = strchr(p, '\n');
    if (!p) return true;
    p++;
    size_t b = 0u;
    while ((p[b] >= '0' && p[b] <= '9') || (p[b] >= 'a' && p[b] <= 'z') ||
           (p[b] >= 'A' && p[b] <= 'Z'))
        b++;
    if (b > 0u && b < sizeof out->badge && !p[b]) memcpy(out->badge, p, b);
    return true;
}

/* A loaded set's message fields. */
typedef struct NkGuestSetLoadedNotice {
    char title[NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX];
    uint32_t unlocked;
    uint32_t total;
} NkGuestSetLoadedNotice;

/* One count of one to nine decimal digits at p, ending at a line feed or the text's end: the
 * character after it, or NULL when there is none. */
static inline const char *nk_guest_memory_notification_count(const char *p, uint32_t *out) {
    uint32_t value = 0u;
    size_t digits = 0u;
    while (p[digits] >= '0' && p[digits] <= '9' && digits < 9u)
        value = value * 10u + (uint32_t)(p[digits++] - '0');
    if (digits == 0u || (p[digits] != '\n' && p[digits] != '\0')) return NULL;
    *out = value;
    return p + digits;
}

/* True, with out filled, for a loaded-set message: its title (cut at a whole UTF-8 character to
 * fit) and both counts, with no more unlocked than the set holds. False, with out zeroed, for
 * any other message, a missing field or anything after the second count. */
static inline bool nk_guest_memory_notification_set_loaded(const char *text,
                                                           NkGuestSetLoadedNotice *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    const char *p =
        nk_guest_memory_notification_after(text, NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED);
    if (!p) return false;
    size_t n = 0u;
    while (p[n] && p[n] != '\n') n++;
    if (n == 0u || p[n] != '\n') return false;
    uint32_t unlocked = 0u;
    uint32_t total = 0u;
    const char *end = nk_guest_memory_notification_count(p + n + 1u, &unlocked);
    if (!end || *end != '\n') return false;
    end = nk_guest_memory_notification_count(end + 1, &total);
    if (!end || *end != '\0' || unlocked > total) return false;
    if (n >= sizeof out->title) {
        n = sizeof out->title - 1u;
        while (n > 0u && ((unsigned char)p[n] & 0xC0u) == 0x80u) n--; /* a whole character */
    }
    memcpy(out->title, p, n);
    out->title[n] = '\0';
    out->unlocked = unlocked;
    out->total = total;
    return true;
}

/* An exclusive lock on a file that other programs lock too: Win32 locks byte 0
   with LockFileEx, which excludes Python's msvcrt.locking on it; POSIX uses
   flock, which excludes Python's fcntl.flock. The file is created when missing
   and left in place. The OS releases the lock when its holder exits. */
typedef enum {
    NK_FILE_LOCK_OK = 0,  /* held, or never tried */
    NK_FILE_LOCK_HELD,    /* another holder kept it for the whole wait */
    NK_FILE_LOCK_IO       /* the file could not be opened or locked at all */
} NkFileLockFailure;

typedef struct {
    void *native_handle;  /* Win32 */
    int fd;               /* POSIX */
    bool held;
    NkFileLockFailure failure; /* why the last acquire returned false */
} NkFileLock;

/* One running program per name (#2006): the player takes one per data folder, so a second
   start on the same library and settings finds the first instead of opening beside it. */
typedef enum {
    NK_INSTANCE_ACQUIRED = 0,  /* this process holds it now */
    NK_INSTANCE_RUNNING,       /* another live process holds it; see owner_pid */
    NK_INSTANCE_UNAVAILABLE    /* the OS refused the objects: run unguarded, say so */
} NkInstanceResult;

typedef struct {
    void *mutex;    /* Win32: the named mutex */
    void *mapping;  /* Win32: a named page holding the holder's process ID */
    bool held;
    int owner_pid;  /* after NK_INSTANCE_RUNNING: the holder's process ID, 0 when not yet known */
} NkSingleInstance;

/* Win32: a named mutex in this sign-in session, named by a hash of `name` (case, slash
   direction and trailing separators ignored, as Windows paths compare). A holder that ended
   without releasing it (a crash) leaves it abandoned, and the next start takes it over. A
   mutex belongs to a thread: acquire and release on the same thread, and a second acquire on
   the holding thread succeeds again.
   POSIX: there is no guard yet. Every call returns NK_INSTANCE_ACQUIRED and a second start
   opens beside the first. */
NkInstanceResult nk_platform_single_instance_acquire(NkSingleInstance *instance, const char *name);
/* Release and close what acquire opened; safe on a zeroed or already released instance. */
void nk_platform_single_instance_release(NkSingleInstance *instance);

/* Take the lock on path, trying again every 50 ms for up to timeout_ms (0 tries
   once). False when another holder keeps it that long, or keeps removing or replacing the
   file each time this one locks it (lock->failure HELD), or the file cannot be opened or
   locked (IO). */
bool nk_platform_file_lock_acquire(NkFileLock *lock, const char *path, unsigned timeout_ms);
/* Test once, without waiting, whether another holder keeps the lock on an existing file,
   the same lock nk_platform_file_lock_acquire takes. Nothing is created: the file is
   opened only when it exists (POSIX: never through a symlink), locked, and released at
   once. True when it was free. False with *failure (may be NULL) HELD when another holder
   keeps it, or IO when it cannot be opened or locked (a missing file included), or when
   the name no longer opens the file that was locked (removed or replaced meanwhile). */
bool nk_platform_file_lock_probe_existing(const char *path, NkFileLockFailure *failure);
/* Release a lock; one not held is left alone. */
void nk_platform_file_lock_release(NkFileLock *lock);
/* Close this reference without unlocking: on POSIX a child that inherited the locked
   descriptor (nk_platform_spawn_locked_process) keeps the lock until it exits. Win32 has no
   inherited reference, so this is nk_platform_file_lock_release there. */
void nk_platform_file_lock_drop(NkFileLock *lock);
/* A worker's pause between two tries, under a second. Never on the thread that draws. */
void nk_platform_sleep_ms(unsigned ms);

#ifdef NK_PLATFORM_MOVE_WAIT
/* The waiting moves' one loop, for the hosts' own files alone: each defines what is below it. */
static uint64_t move_clock_ms(void);
static bool move_waits_ended(void);
/* One try. *held: a program has one of the two open, so a later try may do. */
static int move_try(const char *from, const char *to, int (*move)(const char *, const char *), bool *held);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* The error of a move that a test's file refuses. */
static void move_refused_as_held(void);
#endif

static int move_wait(const char *from, const char *to, int (*move)(const char *, const char *),
                     NkMoveWait *wait) {
    uint64_t before = 0u;
    for (bool first = true;; first = false) {
        bool held;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
        const bool on_test_clock = g_nk_platform_test_move_held != NULL;
        if (on_test_clock && g_nk_platform_test_move_held(from, to, g_nk_platform_test_move_clock_ms)) {
            held = true;
            move_refused_as_held();
        } else
#endif
        {
            const int moved = move_try(from, to, move, &held);
            if (!held) return moved;
        }
        /* The system's error is the last try's, for a caller that names it. */
        if (wait->left_ms == 0u || (!wait->also_when_closing && move_waits_ended())) return -1;
        if (first) before = move_clock_ms();
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
        if (on_test_clock) g_nk_platform_test_move_clock_ms += 50u;
        else
#endif
        nk_platform_sleep_ms(50u);
        const uint64_t now = move_clock_ms();
        wait->left_ms = now - before < wait->left_ms ? wait->left_ms - (uint32_t)(now - before) : 0u;
        before = now;
    }
}
#endif

/* Structured path routing */
bool nk_platform_get_path(NkPathType type, char *out_path, size_t max_len);

/* Point every per-user folder of this process at `path` instead of the
 * platform default, the player's counterpart of nk_cli's --user-data-root:
 * NK_PATH_DATA (the library, title manifests, packages, staged games, fonts)
 * is `path` itself, and NK_PATH_CONFIG, NK_PATH_CACHE, NK_PATH_LOGS and
 * NK_PATH_SAVES are its config, cache, logs and saves folders, so nothing of
 * the default profile is read or written. NULL or "" restores the default.
 * Returns false, leaving the previous setting, when the path is too long.
 * Call before the first lookup. */
bool nk_platform_set_app_data_dir_override(const char *path);
/* The host's local time zone: its standard offset from UTC in minutes (east of UTC positive)
 * and whether daylight saving is in effect now. False when the host does not say. */
bool nk_platform_local_time_zone(int *standard_minutes, bool *daylight_now);
/* The operating system's own display preferences, read on every call so a change takes effect
 * without a restart. On Windows, reduced motion is "Animation effects" turned off
 * (SPI_GETCLIENTAREAANIMATION) and high contrast is a contrast theme in use (SPI_GETHIGHCONTRAST).
 * On Android, reduced motion is "Remove animations" turned on (ValueAnimator.areAnimatorsEnabled
 * false, read through JNI on the calling thread) and high contrast is false. Only the launcher
 * asks there: a game may run on a guest's stack, where no Java call is allowed (sr_coro.h), so it
 * gets the launcher's answer in SR_REDUCE_MOTION (#5951). Elsewhere the player
 * reads no such setting and both are false. */
bool nk_platform_prefers_reduced_motion(void);
bool nk_platform_high_contrast(void);
/* Whether the connection in use may charge for data (#5103). Android answers from its own
 * metered flag (AppUpdate.connectionMayCharge, through JNI), and true when it can't say, so the
 * player asks. Elsewhere false: the desktops ask nothing before a download. */
bool nk_platform_connection_may_charge(void);
/* Resolve the canonical per-user data directory without creating it. */
bool nk_platform_resolve_app_data_dir(char *out_path, size_t max_len);
/* nk_platform_get_path's folder for `type`, without creating it. */
bool nk_platform_resolve_path(NkPathType type, char *out_path, size_t max_len);
/* This program's own executable, as UTF-8 (GetModuleFileNameW on Windows,
 * /proc/self/exe on Linux). False where the platform does not say. */
bool nk_platform_get_executable_path(char *out_path, size_t max_len);
/* Get/create the canonical per-user data directory. */
bool nk_platform_get_app_data_dir(char *out_path, size_t max_len);
/* What a refusal says when a path under that folder does not fit (#4886). */
#define NK_DATA_FOLDER_PATH_LONG_TEXT \
    "The path to Nakagawa's data folder is too long. Use a shorter data folder location, "  \
    "then try again."
/* Resolve the pre-canonical Windows profile location used by older builds.
 * Returns false on non-Windows hosts or when USERPROFILE is unavailable. */
bool nk_platform_get_legacy_app_data_dir(char *out_path, size_t max_len);
/* The default per-user folders of a Linux or macOS install (#324, nk_data_migrate.h): both
 * layouts' folders, whether each exists, and the one this process uses, decided by the rule there
 * the first time a folder is looked up. False, with *out cleared, where there is one layout (Windows,
 * Android) or an override names the folders (--user-data-root, portable mode). */
struct NkUserDataLayout;
bool nk_platform_user_data_layout(struct NkUserDataLayout *out);

/* The user's Desktop folder, where a first run's file pickers open. Windows:
 * FOLDERID_Desktop, which follows a Desktop the user or a sync tool moved.
 * POSIX: the Desktop folder in the home folder when it exists, else the home
 * folder itself. False when there is none. */
bool nk_platform_get_desktop_dir(char *out_path, size_t max_len);
/* The user's personal folders. */
typedef enum {
    NK_PERSONAL_DOCUMENTS = 0,
    NK_PERSONAL_DOWNLOADS,
    NK_PERSONAL_MUSIC,
    NK_PERSONAL_PICTURES,
    NK_PERSONAL_VIDEOS,
    NK_PERSONAL_DESKTOP,
    NK_PERSONAL_COUNT
} NkPersonalDir;
/* Where one of them is. Windows: its known folder (FOLDERID_Documents and so on),
 * which follows a folder the user or a sync tool moved. POSIX: the folder the
 * desktop's user-dirs.dirs names (XDG_DOCUMENTS_DIR and so on, in
 * $XDG_CONFIG_HOME or ~/.config), so a localized name is found, else the folder of
 * the English name in the home folder. False when it does not exist. Unlike
 * nk_platform_get_desktop_dir, NK_PERSONAL_DESKTOP never falls back to the home
 * folder. */
bool nk_platform_get_personal_dir(NkPersonalDir which, char *out_path, size_t max_len);
#if defined(_WIN32) || defined(_WIN64)
/* nk_platform_sync_dir with flush in place of FlushFileBuffers (its signature, without
 * windows.h), so a test can give it an error that no local drive returns. */
bool nk_platform_win32_sync_dir_with(const char *dir, int (__stdcall *flush)(void *handle));
/* The NkVolumeKind of a GetDriveTypeW result (DRIVE_FIXED and so on), as
 * nk_platform_volume_info reports it. Unit-testable without the drive itself. */
NkVolumeKind nk_platform_volume_kind_from_drive_type(unsigned int drive_type);
/* Unit-testable Windows base selection: LOCALAPPDATA, Known Folder, APPDATA.
 * USERPROFILE is deliberately not a candidate. */
bool nk_platform_resolve_windows_data_base(
    const char *known_local_app_data,
    const char *local_app_data,
    const char *roaming_app_data,
    char *out_base,
    size_t max_len
);

/* Windows.Gaming.Input's complete list of hardware IDs, or zero if unavailable,
 * incomplete or too large. Read and close it on the event loop's thread (#4312). */
size_t nk_platform_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap);
void nk_platform_close_controllers(void);
#else
static inline size_t nk_platform_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap) {
    (void)vendors;
    (void)products;
    (void)cap;
    return 0;
}
static inline void nk_platform_close_controllers(void) {}
#endif

/* Convert a validated Shift-JIS (CP932) archive member path to the host path encoding.
 * Windows and macOS (APFS/HFS+ requires valid UTF-8 filenames) transcode CP932 to UTF-8;
 * other POSIX hosts copy the format-native bytes unchanged. */
bool nk_platform_sjis_to_host_path(const char *member, char *out_path, size_t out_size);

/* Resolve `path` to an absolute path in `out_path`.
 *
 * The runtime refuses a relative SR_DATAROOT ("configured but is not a valid
 * absolute path") and then declines to build an index at all, so a launch
 * assembled from a relative working directory silently lost its data root.
 * Returns false and leaves `out_path` untouched when the path cannot be
 * resolved. Win32 uses GetFullPathNameA (which does not require the path to
 * exist); POSIX uses realpath (which does), so callers should resolve paths
 * they have already confirmed. */
bool nk_platform_absolute_path(const char *path, char *out_path, size_t max_len);

/* The path the existing file or folder at `path` really has, every symlink,
 * junction, mount alias (subst), short 8.3 name and "." or ".." resolved, so two
 * names of one folder compare equal. POSIX: realpath. Win32: the handle's final
 * path (GetFinalPathNameByHandleW), without its \\?\ prefix. False when the path
 * does not exist or cannot be resolved. */
bool nk_platform_real_path(const char *path, char *out_path, size_t max_len);

/* Open the regular file at `path` for reading in binary mode, refusing anything
 * else: a symlink, junction or other reparse point (a cloud placeholder among
 * them) is not followed, and a folder, a device or a FIFO is not opened. Checked on
 * the open handle, so the file cannot be swapped for a link between a check and the
 * open. NULL on refusal or failure. */
FILE *nk_platform_open_regular_file(const char *path);
/* The same open for a file another program may be writing to. On Windows
 * nk_platform_open_regular_file refuses such a file, and keeps others from writing while it is
 * open; this one does neither (#5900). The caller checks that the bytes stayed as they were. */
FILE *nk_platform_open_regular_file_shared(const char *path);

typedef struct {
    int64_t seconds;
    uint32_t nanoseconds;
} NkFileWriteTime;

/* Last-write time of an open regular file, in Unix seconds and nanoseconds. */
bool nk_platform_file_write_time(FILE *file, NkFileWriteTime *out);
/* Gives an open file that last-write time. Call it after the last write to `file`, which would
 * move the time again. False when the host or the file system does not take it. It flushes the
 * file first; nk_platform_sync_file afterwards still reports a flush that failed here. */
bool nk_platform_set_file_write_time(FILE *file, NkFileWriteTime when);

/* Open the file at `path` for reading in binary mode and, while the stream stays
 * open, keep other programs from changing it where the platform can. Windows:
 * the handle shares reads only, so no other open may write to, replace, rename
 * or delete the file until it is closed, on a local volume or a server that
 * enforces share modes. When another program already has the file open for
 * writing (a seeding or syncing program), that open is refused by the system;
 * the file is then opened shared, as an ordinary read, and *opened_shared is set
 * so the caller can say so. POSIX has no such share mode: the stream is an
 * ordinary read and a writer is not stopped (*opened_shared stays false). Either
 * way a caller that needs the bytes to stay put still checks them. NULL only
 * when the file cannot be opened for reading at all; errno then says why, and
 * is EACCES (Windows ERROR_ACCESS_DENIED; POSIX EACCES or EPERM) when this
 * account may not read the file. opened_shared may be NULL. */
FILE *nk_platform_open_read_deny_writes(const char *path, bool *opened_shared);

/* What else than the size and write time (which any writer can set back) tells
 * whether the file at `path` changed: its change time (POSIX st_ctim in
 * nanoseconds; Windows the NTFS ChangeTime) and its identity (POSIX st_dev and
 * st_ino; Windows the volume serial number and file index). Read again after a
 * change, they catch:
 *   - POSIX: any write, rename or replacement, even one undone afterwards (bytes
 *     and write time restored, or renamed away and back), since no ordinary
 *     program can set st_ctim; nothing holds the file open against writers.
 *   - Windows, while nk_platform_open_read_deny_writes holds the file with
 *     writes denied (a local volume, or a server that enforces share modes): no
 *     other program can write, rename or replace it, so nothing is undone; these
 *     fields are a second check only.
 *   - Windows, when the file was opened shared because another program has it
 *     open for writing: that program can write it but not rename or replace it
 *     while it is held. A write it undoes is caught by ChangeTime, unless the
 *     program also sets ChangeTime back, which Windows lets a writer do; only a
 *     change still in place when the caller reads the file again is then caught.
 * A file system that keeps no change time of its own (FAT32, exFAT) adds
 * nothing over the write time there. A field the file system does not report,
 * or a call that fails, leaves 0; a caller compares 0 like any other value, so
 * a field 0 both times never differs and 0 against a value is a change. Never
 * blocks another open. */
void nk_platform_file_change_identity(const char *path, uint64_t *changed, uint64_t *volume,
                                      uint64_t *file_id);

/* Change times move only with the system's clock tick (a few milliseconds, up
 * to 16 on Windows), so a second change in the tick of the first leaves the
 * same time. Returns once that clock is past `changed` (a change time from
 * nk_platform_file_change_identity): any later change then gets a new time, on
 * a local volume that keeps times as fine as that clock. One with coarser times
 * (FAT two seconds, HFS+ one) can still give a change and its undoing the same
 * time. At once for 0 and for a file not changed just now; otherwise it waits
 * for the rest of that tick. False, without waiting, for a time more
 * than a tenth of a second ahead (another computer's clock, or this one was set
 * back), and after 100 pauses of about a millisecond. */
bool nk_platform_file_clock_past(uint64_t changed);

/* Whether `path` is longer than the file APIs this process uses accept, so a
 * create or open of it fails for its length alone. Windows uses extended
 * names even with long paths off. A caller may ask after a create or
 * open failed, to tell a too-long path apart from a damaged input, or before it
 * creates anything, as Bring In does for every path it would write (#3854). */
bool nk_platform_path_exceeds_limit(const char *path, bool is_directory);

/* External tools lack our path conversion. Make creates folders and the game
 * loads libraries under its own manifest. */
bool nk_platform_external_path_too_long(const char *path, bool build);

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
void nk_platform_test_classic_limits(bool on);
#endif

/* Process handle abstraction */
typedef struct {
    void *native_handle;
    void *job_handle;
    int process_id;
    bool is_active;
    /* A POSIX child can only be reaped once. nk_platform_is_process_running
       reaps it to learn that it exited, which would otherwise throw the exit
       status away and leave nk_platform_wait_process nothing to report. The
       status is cached here instead. Win32 keeps the handle open and reads the
       code on demand, so it never sets these. */
    bool has_cached_exit;
    int cached_exit_code;
    /* Android: the word the title's process recorded with exit status 127 (TitleLibrary.StartFailure),
       or "". */
    char android_start_failure[16];
    /* Why the last nk_platform_spawn_process into this handle failed, as the
       OS said it: GetLastError() after CreateProcessW on Win32, errno on POSIX,
       where a failed exec (EACCES, ENOENT, ENOEXEC) or child set-up fails the
       spawn with its own errno. 0 when the spawn succeeded or failed before the
       OS was asked. */
    int spawn_error;
    /* Set by nk_platform_spawn_tool on Android, where a tool program is an ordinary forked
       child and a title is another app process: the process calls below take this handle
       down the fork/exec route instead of the title route. False everywhere else. */
    bool tool_child;
    /* Set by nk_platform_terminate_process: the process was asked to end. While it is still
       seen running, a look (nk_platform_is_process_running) forces its end again without a
       wait: about once a second (NK_PLATFORM_FORCE_AGAIN_MS since stop_forced_ms, a time on the
       backend's own clock), and for an Android title, whose process may not exist yet, at every
       look, which ends it or keeps it from starting. */
    bool stop_requested;
    uint64_t stop_forced_ms;
} NkProcessHandle;

/* What the OS error a refused process start carries says about the refusal.
   Only Win32 reports these; every POSIX error reads as NK_SPAWN_BLOCK_NONE. */
typedef enum {
    NK_SPAWN_BLOCK_NONE = 0,
    /* ERROR_ACCESS_DENIED. Microsoft Defender's attack surface reduction rules
       refuse a program this way, as do file permissions. */
    NK_SPAWN_BLOCK_ACCESS_DENIED,
    /* ERROR_VIRUS_INFECTED or ERROR_VIRUS_DELETED: the antivirus found a threat. */
    NK_SPAWN_BLOCK_THREAT,
    /* ERROR_ACCESS_DISABLED_BY_POLICY, ERROR_ACCESS_DISABLED_NO_SAFER_UI_BY_POLICY or
       ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION: a software restriction, AppLocker or
       App Control policy. */
    NK_SPAWN_BLOCK_POLICY
} NkSpawnBlock;

NkSpawnBlock nk_platform_spawn_block(int os_error);

/* The OS's own one-line text for an error code (FormatMessageW on Win32,
   strerror on POSIX), without a trailing newline. False when it has none. */
bool nk_platform_describe_os_error(int os_error, char *out, size_t out_size);

/* Spawn a child process with specified arguments, environment variables, and working directory.
 * argv: NULL-terminated array of arguments (argv[0] is program path)
 * envp: NULL-terminated array of "KEY=VAL" strings, or NULL to inherit current environment
 * working_directory: working directory path, or NULL to inherit current
 * output_log_path: optional append-only destination for stdout and stderr; when
 *                  absent, Windows sends those streams to NUL and creates no console
 */
bool nk_platform_spawn_process(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessHandle *out_process
);

/* Start a game while its launcher holds the shared Memory Stick's lock (#2744). POSIX desktop
 * gives the child a duplicate of the locked descriptor across exec, so the stick stays held
 * while the runtime lives even if the launcher ends first. On Android the title asks the launcher
 * for one before it loads any game code, and ends itself (127, STICK_HANDOFF_FAILED in its log)
 * without it. On Win32 the launcher's handle holds the lock, and the child runs in the
 * launcher's kill-on-close job. The caller keeps its own reference until it
 * sees the child exit. False, starting nothing, when the lock is not held.
 *
 * A game started by this call or by nk_platform_spawn_process ends with its launcher, however
 * the launcher goes (closed, crashed or killed), so it never plays on unseen: on Win32 by the
 * job, on Linux by the parent-death signal ("A game ends with its launcher" in
 * nk_platform_posix.c), where it holds the stick until it has ended. macOS has neither and is
 * as it was; an Android title is another app process and lives by Android's rules. */
bool nk_platform_spawn_locked_process(const char *executable_path,
                                      const char *const *argv, const char *const *envp,
                                      const char *working_directory, const char *output_log_path,
                                      const NkFileLock *lock, NkProcessHandle *out_process);

/* Whether a game started by nk_platform_spawn_locked_process keeps the shared Memory Stick
 * held for as long as it runs, even when its launcher ends first (#2744): true on POSIX desktop
 * (the child inherits the locked descriptor), Android (the title takes a duplicate of it, #3919)
 * and Win32 (the child dies with the launcher's job). Where it is false, a package launch keeps
 * the game's own save folder (SHARED_STICK_DEFERRED). */
bool nk_platform_title_holds_launch_lock(void);

/* The scheduling priority a spawned process starts at. Its children inherit it, so a
 * low-priority package build keeps every compiler it starts low too. */
typedef enum {
    NK_PROCESS_PRIORITY_NORMAL = 0,
    /* Win32 BELOW_NORMAL_PRIORITY_CLASS; POSIX nice NK_PLATFORM_LOW_PRIORITY_NICE. A game
       at normal priority then always runs first, and the process uses what is left. */
    NK_PROCESS_PRIORITY_LOW
} NkProcessPriority;

/* The POSIX nice value of NK_PROCESS_PRIORITY_LOW. */
#define NK_PLATFORM_LOW_PRIORITY_NICE 10

/* nk_platform_spawn_process, with the child started at `priority`. The child never runs
 * a single instruction at a higher priority: Win32 sets the class at creation and POSIX
 * before exec. A priority the OS refuses fails the spawn. */
bool nk_platform_spawn_process_at_priority(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessPriority priority,
    NkProcessHandle *out_process
);

/* The priority a running child has now, as NK_PROCESS_PRIORITY_LOW when it runs below
 * normal (any lower class or nice value counts) and NORMAL otherwise. False when the OS
 * cannot say, or for an Android title, which runs in another app process rather than as a
 * child (an Android tool child reads as on the desktop). */
bool nk_platform_process_priority(const NkProcessHandle *process, NkProcessPriority *out);

/* Starts one of the application's own tool programs (the package build's Python, compiler and
 * make, an archive tool), with the same arguments and handle as nk_platform_spawn_process.
 * On the desktop it is nk_platform_spawn_process. On Android an app may run only programs its
 * APK ships, from the native library folder (it may not execute files it wrote: #360), and a
 * title is started through TitleActivity instead; there it forks and execs executable_path only
 * when nk_platform_path_is_tool_in_dir() accepts it for nk_platform_get_tool_dir(), and fails
 * with spawn_error EACCES for any other program. */
bool nk_platform_spawn_tool(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessHandle *out_process
);

/* POSIX desktop only. Runs a tool with input_fd as standard input and the supplied
 * complete environment. The caller owns input_fd and keeps it open through spawn. */
bool nk_platform_spawn_tool_with_input(const char *executable_path, const char *const *argv,
                                       const char *const *environment, int input_fd,
                                       const char *output_log_path, NkProcessHandle *out_process);

/* nk_platform_spawn_tool, with the child started at `priority` as
 * nk_platform_spawn_process_at_priority starts it. On Android the tool-folder rule applies
 * first, at every priority, and a low tool child is niced before exec as on the desktop. */
bool nk_platform_spawn_tool_at_priority(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessPriority priority,
    NkProcessHandle *out_process
);

/* The folder the application's bundled tool programs are in: on Android the folder this code
 * was loaded from, which is the APK's native library folder. False on hosts that bundle no
 * tools there (the desktop finds its tools on PATH or in the prerequisites folder). */
bool nk_platform_get_tool_dir(char *out_path, size_t max_len);

/* The folder an app unpacks its bundled files to when that is a folder of its own: on Android
 * NK_ANDROID_APP_DIR, the app's files folder, where the APK's "app" asset tree lands (the UI
 * fonts, the project fonts under font/, the bundled titles). False on the desktop, whose bundled
 * files are installed beside the program. */
bool nk_platform_get_bundled_files_dir(char *out_path, size_t max_len);

/* App-specific external package inbox on arm64 Android, or NULL when unavailable.
 * The launcher activity sets this environment value before starting the player. */
const char *nk_platform_android_package_inbox(void);

/* Android only: the backend that defines these is nk_platform_posix.c's Android build, and only
 * Android code calls them; other hosts declare them and never link them.
 *
 * One HTTPS GET through the system's own client (HttpsGet.java), for the opt-in features that
 * connect (#5102): it follows no redirect, and sends the request line, user_agent and the
 * client's own headers. True when an answer arrived: head, and answer, which reads the body and
 * is closed once, on the same thread. False when no answer arrived (no connection, a TLS
 * failure, a timeout), when go_on ended it, or when the app's HttpsGet was not found.
 *
 * go_on is asked on the calling thread about every NK_ANDROID_HTTPS_WAIT_MS while the call, or a
 * read of the answer, waits for the network. False gives the request up at once, whatever the
 * network does (#5211). It and its context are used until the answer is closed; NULL never
 * gives up. */
#define NK_ANDROID_HTTPS_WAIT_MS 100
typedef struct NkAndroidHttps NkAndroidHttps;
typedef bool (*NkAndroidHttpsGoOn)(void *context);
typedef struct {
    int status;
    char location[2048];   /* Location; empty when absent or too long to keep */
    char media_type[96];   /* Content-Type; empty when absent, "?" when too long to keep */
    bool has_length;       /* whether the answer has a Content-Length */
    uint64_t length;
} NkAndroidHttpsHead;
bool nk_platform_android_https_get(const char *url, const char *user_agent,
                                   NkAndroidHttpsGoOn go_on, void *go_on_context,
                                   NkAndroidHttpsHead *head, NkAndroidHttps **answer);
/* Up to capacity bytes of the body; 0 bytes read with true at its end. False when the read
 * failed or go_on ended it, and then no later read is made. */
bool nk_platform_android_https_read(NkAndroidHttps *answer, unsigned char *buffer,
                                    size_t capacity, size_t *bytes_read);
void nk_platform_android_https_close(NkAndroidHttps *answer);

/* What AppUpdate.install answered (AppUpdate.java): the system installed the update, the player
 * was sent to the "install unknown apps" setting, the file is not this app or another certificate
 * signed it, the player declined Android's prompt, Android refused it, or there was no launcher
 * window to ask from, or the download changed or disappeared. The values are AppUpdate's constants. */
enum {
    NK_ANDROID_UPDATE_INSTALLED = 0,
    NK_ANDROID_UPDATE_NEEDS_PERMISSION = 1,
    NK_ANDROID_UPDATE_NOT_THIS_APP = 2,
    NK_ANDROID_UPDATE_CANCELLED = 3,
    NK_ANDROID_UPDATE_FAILED = 4,
    NK_ANDROID_UPDATE_NO_WINDOW = 5,
    NK_ANDROID_UPDATE_CHANGED = 6,
    NK_ANDROID_UPDATE_MISSING = 7
};
/* Android only, as above: hands the APK at apk_path to the system installer and waits for its
 * answer, one of the values above. On the update's own thread, never the UI's. */
int nk_platform_android_install_update(const char *apk_path, const char *expected_sha256);

/* True when path resolves, symbolic links followed, to a regular file directly inside dir (not
 * in a folder below it): the rule nk_platform_spawn_tool applies on Android. Windows has no
 * bundled tool folder, and its backend answers false. */
bool nk_platform_path_is_tool_in_dir(const char *dir, const char *path);

bool nk_platform_is_process_running(NkProcessHandle *process);
int nk_platform_wait_process(NkProcessHandle *process, int timeout_ms);
/* Gives the foreground to the child's visible top-level window. The caller must
   be the foreground process, as a launcher that just started the child is.
   False when the child has no such window yet, or where there is no window
   system to ask (the POSIX build). */
bool nk_platform_bring_process_window_to_front(const NkProcessHandle *process);
/* Ends the process and what it started, then waits a bounded time for it to go, so a stopped
   process is not still writing once the caller goes on. POSIX asks first (SIGTERM, and SIGCONT
   for a stopped program), forces two seconds later (SIGKILL) and reaps the child (up to about
   3 s): both go to the child's process group, to the child itself when it has left the group,
   and on Linux and Android to the processes it started outside the group. Win32 has no request
   that a program must honour, so it forces at once: the job, the process (opened again by its
   number when the handle may not end it and the creation times match) and the processes it
   started outside the job; then it waits up to NK_PLATFORM_TERMINATE_WAIT_MS. On both,
   is_active stays true when it had not ended by then, and the handle stays valid for a later
   nk_platform_is_process_running. The caller's thread blocks for that wait. An Android title
   gets SIGKILL and up to 1 s, after a ".stop" file that keeps a process Android starts again
   for the same launch from playing; one whose process does not exist yet is told not to start
   that way, and counts as ended only once it is. No signal and no terminate goes to a process
   by a number alone: see "Whose number it is" (POSIX), "What a stop reaches" (Win32) and the
   title's launch lock (Android) in the backends.
   A process that has not ended by then is not left at that: every NK_PLATFORM_FORCE_AGAIN_MS
   the next nk_platform_is_process_running that still sees it forces its end again (POSIX:
   SIGKILL; Win32: the job and the process are terminated), after the look, so only the
   process the handle follows is hit, and without a wait, so a look takes no longer for it.

   What is left after all that is what the system itself cannot end, and only that. A forced
   close asks nothing of the program, but the system carries it out when the program's threads
   leave the kernel. Windows: TerminateProcess "stops execution of all threads within the
   process and requests cancellation of all pending I/O. The terminated process cannot exit
   until all pending I/O has been completed or canceled" (Microsoft Learn, TerminateProcess
   function, Remarks). Linux: SIGKILL "cannot be caught, blocked, or ignored" (signal(7)), but
   a thread in an uninterruptible sleep, state D in ps(1) and proc_pid_stat(5), takes no signal
   before the call it sleeps in returns. So a thread stuck inside a driver keeps its process,
   on either system, until the driver lets go; the forced close goes on being repeated, and
   takes effect when it does. The player is told that the game could not be stopped and may
   still be running (GAME_STOP_FAILED), and no more than that: no text the player reads
   promises that a forced close always ends a game. A host policy that refuses every signal
   (EPERM, reported as PROCESS_STOP_REFUSED) is the system's own refusal in the same way. */
#define NK_PLATFORM_TERMINATE_WAIT_MS 2000
#define NK_PLATFORM_FORCE_AGAIN_MS 1000u
void nk_platform_terminate_process(NkProcessHandle *process);
void nk_platform_close_process(NkProcessHandle *process);
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLATFORM_STOP_TEST_SEAM)
/* Test seam: a child the host does not end. While `process_id` is named here, the backend
   leaves out every end it would ask of or force on that process, its group or job and the
   processes it started; its waits and looks run as always. A test then has a child that
   outlives a stop without a gap in the stop to stage one with. 0 names none; one at a time.
   Win32 and the POSIX fork/exec children have it; an Android title does not. */
#define NK_PLATFORM_HAS_STOP_TEST_SEAM 1
void nk_platform_test_set_unstoppable(int process_id);
/* Test seam, POSIX: the system has no pidfds, as before Linux 5.3 or in a sandbox that refuses
   them, so every process is taken by its number and start time. */
void nk_platform_test_set_no_pidfd(bool none);
#endif
/* Whether nk_platform_bring_process_window_to_front can work on this host at all. Win32 can;
   no POSIX backend raises another process's window (X11 and Wayland leave focus to the
   window manager), so a false from the raise there is expected rather than a failure. */
bool nk_platform_can_front_process_windows(void);

/* ---- A game's output through its launcher (#3750) --------------------------------------
 *
 * A game's stdout and stderr go to a pipe that the launcher reads, instead of straight into a
 * file, so the launcher sees every line and can keep the file it writes within a fixed size
 * (nk_launch.h, NK_LAUNCH_RUN_LOG_MAX_BYTES). */

/* Whether this host starts a game as a child whose output a pipe can carry: true on the
   desktop. False on Android, where a title is an app process of its own that writes its run
   log itself (NK_ANDROID_LOG_FILE), and on hosts that start no games. */
bool nk_platform_can_relay_game_output(void);

/* The read end of a relayed child's output pipe; opaque. */
typedef struct NkOutputPipe NkOutputPipe;

/* nk_platform_spawn_process (lock NULL) or nk_platform_spawn_locked_process (lock held), with
   the child's stdout and stderr both sent to a new pipe whose read end is returned in
   *out_pipe. Nothing else inherits the write end, so the read sees end of file once the child
   and the processes it started have closed it. False, starting nothing and with *out_pipe
   NULL, when the pipe or the process cannot be made (spawn_error says why, as for the
   other spawns), or where nk_platform_can_relay_game_output() is false (ENOTSUP). */
bool nk_platform_spawn_relayed_process(const char *executable_path,
                                       const char *const *argv, const char *const *envp,
                                       const char *working_directory, const NkFileLock *lock,
                                       NkOutputPipe **out_pipe, NkProcessHandle *out_process);

/* Read what the pipe holds, waiting up to timeout_ms for something to arrive. Returns the
   number of bytes read (at most capacity), 0 at end of file (every writer has closed it),
   NK_OUTPUT_PIPE_TIMEOUT when nothing came in time, or NK_OUTPUT_PIPE_ERROR with the OS
   error in *os_error (when given). One thread reads a pipe at a time. */
#define NK_OUTPUT_PIPE_TIMEOUT (-2L)
#define NK_OUTPUT_PIPE_ERROR (-1L)
long nk_platform_output_pipe_read(NkOutputPipe *pipe, void *buffer, size_t capacity,
                                  unsigned timeout_ms, int *os_error);
/* Close the read end and free the pipe; NULL is allowed. A writer still running then gets
   EPIPE or ERROR_NO_DATA on its next write. A POSIX writer that has not ignored SIGPIPE is
   ended by it instead; the runtime ignores it when relayed (nk_shared_output_relay_prepare),
   so on POSIX a game whose launcher ends or stops reading goes on running (#2744). */
void nk_platform_output_pipe_close(NkOutputPipe *pipe);

/* A thread of this process, for the launcher's output relay; opaque. */
typedef struct NkThread NkThread;
/* Start fn(argument) on a new thread. False, starting nothing, when the OS refuses. */
bool nk_platform_thread_start(NkThread **out_thread, void (*fn)(void *argument), void *argument);
/* Wait for the thread to end and free it; NULL is allowed. */
void nk_platform_thread_join(NkThread *thread);

/* A mutex that is not recursive; opaque. */
typedef struct NkMutex NkMutex;
/* NULL when there is no memory for one. */
NkMutex *nk_platform_mutex_create(void);
void nk_platform_mutex_lock(NkMutex *mutex);
void nk_platform_mutex_unlock(NkMutex *mutex);
/* NULL is allowed. */
void nk_platform_mutex_destroy(NkMutex *mutex);

/* Open the launcher's run file for reading and writing, creating it (owner-only on POSIX) when
   it does not exist and keeping what it holds when it does, positioned at its start. While it
   is open, nk_platform_remove_left_behind_file refuses it: on Win32 the handle does not share
   delete access, and on POSIX it holds an exclusive flock. A path that is a symbolic link is
   refused (POSIX O_NOFOLLOW; on Win32 a reparse point is refused after the open). NULL on
   failure, with the OS error in nk_platform_last_os_error(). */
FILE *nk_platform_run_file_open(const char *path);
/* Cut an open file to `size` bytes, after flushing what the stream holds. */
bool nk_platform_file_truncate(FILE *file, uint64_t size);

/* Whether a process with this ID exists now. A process ID can be reused, so a true answer may
   name another program; a caller that removes something on a false answer is then only too
   careful. False for 0 and negative IDs. */
bool nk_platform_process_id_running(int process_id);

/* Remove a file that a launcher which ended left behind, and only such a file. */
typedef enum {
    NK_LEFT_BEHIND_REMOVED = 0,
    NK_LEFT_BEHIND_HELD,       /* a live launcher still has it open (nk_platform_run_file_open) */
    NK_LEFT_BEHIND_NOT_PLAIN,  /* a link, a folder or another kind of file: left alone */
    NK_LEFT_BEHIND_GONE,       /* nothing there any more */
    NK_LEFT_BEHIND_FAILED      /* the OS refused the removal; nk_platform_last_os_error() says why */
} NkLeftBehindResult;
/* Removes path when it is a plain file that no live launcher holds. A symbolic link or other
   reparse point is never followed and never removed, and the file removed is the one checked:
   Win32 deletes through the handle it checked, POSIX unlinks only when the name still names
   the checked file. */
NkLeftBehindResult nk_platform_remove_left_behind_file(const char *path);

/* ---- Host seam ------------------------------------------------------------------------
 *
 * Code outside the nk_platform_*.c backends asks these instead of testing _WIN32,
 * __APPLE__, __linux__ or __ANDROID__ itself (docs/PLATFORM_PORTABILITY.md, "One platform
 * seam"; tools/test_platform_seam.py keeps the count of such tests from growing). */

/* The host this build runs on. User-facing text that names a host's own tools or folders
   chooses its wording from this at run time, so every variant compiles, and is tested, on
   every host. */
typedef enum {
    NK_HOST_WINDOWS = 0,
    NK_HOST_LINUX,
    NK_HOST_MACOS,
    NK_HOST_ANDROID,
    NK_HOST_OTHER_POSIX
} NkHostKind;

NkHostKind nk_platform_host_kind(void);
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
/* Test builds only: nk_platform_host_kind answers `host` from now on, so that a test on a PC
   runs the player's own callers as on an Android device (#4922). Nothing else changes host. */
void nk_platform_test_set_host_kind(NkHostKind host);
#endif

/* Whether nobody can write to this folder because its file system is read-only, rather than
   for want of permission: true for /usr on a Linux system that is updated as one image, where
   the usual package install does not work. False when the folder is missing or the host
   does not say (Windows). */
bool nk_platform_folder_is_read_only(const char *path);

/* What kind of device this is, beside which system it runs (#5109): a Steam Deck is a Linux PC
   and a TV box runs Android, but neither is used like a desk computer. Decided once, from what
   the system reports locally (nothing is sent anywhere), by nk_device_form_from's rule below,
   so the rule compiles and is tested on every host. NK_DEVICE_UNKNOWN
   means "keep today's behaviour"; callers treat it like the host kind alone. */
typedef enum {
    NK_DEVICE_UNKNOWN = 0,
    NK_DEVICE_DESKTOP,
    NK_DEVICE_HANDHELD,
    NK_DEVICE_PHONE_OR_TABLET,
    NK_DEVICE_TV
} NkDeviceForm;

/* What the platform layer read about the device, each NULL when the system did not say
   (nk_platform_device_form, #5109). host is an NkHostKind. */
typedef struct {
    int host;
    const char *board_vendor;  /* Linux: /sys/devices/virtual/dmi/id/board_vendor */
    const char *product_name;  /* Linux: /sys/devices/virtual/dmi/id/product_name */
    const char *steam_deck;    /* SteamDeck, which Steam sets to 1 on a Steam Deck */
    const char *android_form;  /* NK_ANDROID_DEVICE_FORM from the launcher: "tv", "handheld" or "touch" */
} NkDeviceFacts;

/* True when fact, its trailing whitespace ignored, is exactly word. */
static inline bool nk_device_fact_is(const char *fact, const char *word) {
    if (!fact) return false;
    size_t n = strlen(fact);
    while (n && (fact[n - 1] == '\n' || fact[n - 1] == '\r' || fact[n - 1] == ' ' ||
                 fact[n - 1] == '\t')) {
        --n;
    }
    return n == strlen(word) && strncmp(fact, word, n) == 0;
}

/* The device form (an NkDeviceForm) for facts: a Steam Deck (Valve's board, product Jupiter or
   Galileo, or SteamDeck=1) is a handheld; another Windows, Linux or macOS machine a desktop; an
   Android device a TV or handheld when the launcher says so, else a phone or tablet; anything else unknown.
   Trailing whitespace in a fact is ignored, as /sys files end with a newline. Inline, so a
   harness that builds one platform file alone links nothing more. */
static inline int nk_device_form_from(const NkDeviceFacts *facts) {
    if (!facts) return NK_DEVICE_UNKNOWN;
    switch ((NkHostKind)facts->host) {
        case NK_HOST_WINDOWS:
        case NK_HOST_LINUX:
        case NK_HOST_MACOS:
            if (nk_device_fact_is(facts->steam_deck, "1") ||
                (nk_device_fact_is(facts->board_vendor, "Valve") &&
                 (nk_device_fact_is(facts->product_name, "Jupiter") ||
                  nk_device_fact_is(facts->product_name, "Galileo")))) {
                return NK_DEVICE_HANDHELD;
            }
            return NK_DEVICE_DESKTOP;
        case NK_HOST_ANDROID:
            if (nk_device_fact_is(facts->android_form, "tv")) return NK_DEVICE_TV;
            if (nk_device_fact_is(facts->android_form, "handheld")) return NK_DEVICE_HANDHELD;
            return NK_DEVICE_PHONE_OR_TABLET;
        default:
            return NK_DEVICE_UNKNOWN;
    }
}

/* "desktop", "handheld", "phone or tablet", "TV" or "unknown". */
static inline const char *nk_device_form_name(int form) {
    switch (form) {
        case NK_DEVICE_DESKTOP: return "desktop";
        case NK_DEVICE_HANDHELD: return "handheld";
        case NK_DEVICE_PHONE_OR_TABLET: return "phone or tablet";
        case NK_DEVICE_TV: return "TV";
        default: return "unknown";
    }
}

NkDeviceForm nk_platform_device_form(void);
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
/* Test builds only: nk_platform_device_form answers this NkDeviceForm; -1 ends it. */
void nk_platform_test_set_device_form(int form);
#endif

/* Linux Steam integration: discover the common per-user Steam root and conservatively check
   `$HOME/.steam/steam.pid`. The supplied account check distinguishes usable roots from ones
   containing only a userdata directory. These POSIX helpers return false on non-Linux hosts. */
bool nk_platform_linux_steam_find_root(char *root, size_t root_cap,
                                      bool (*has_accounts)(const char *));
bool nk_platform_linux_steam_client_running(void);

/* Path text comparison as the host's file system compares names: Win32 folds ASCII case
   and treats '/' and '\\' as one separator; POSIX compares bytes. Used to find a folder's
   text inside other text (the profile folder in a message, a root above a path). */
bool nk_platform_path_chars_equal(char a, char b);
/* '\\' or '/' on Win32; '/' on POSIX. */
bool nk_platform_is_path_separator(char c);
/* Whether `path` is absolute as written. Win32: a drive letter, ':' and a separator, or two
   separators (a UNC, \\?\ or \\.\ path); POSIX: a leading '/'. The text alone: nothing is
   resolved or looked up. False for NULL. Callers that must refuse Windows device paths check
   nk_platform_path_is_device as well. */
bool nk_platform_path_is_absolute(const char *path);
/* Whether `path` names a Windows device rather than a file or folder. Win32: true for any
   device-namespace path (\\.\ in any slash mix), for the object-manager prefix \??\, for an
   extended-length path (\\?\ in any slash mix) other than its drive form (a drive letter,
   ':' and a separator after the prefix) and its share form (\\?\UNC\server\...), and when
   any component (the last or one before it, a UNC server or share name included) is a
   reserved device name (CON,
   PRN, AUX, NUL, CONIN$, CONOUT$, COM1-COM9, LPT1-LPT9, COM or LPT with a superscript 1-3;
   ASCII case-insensitive, with or without an extension, a colon, trailing dots or spaces).
   Ordinary drive, drive-root and UNC share paths are not devices. POSIX: always false. The
   text alone: nothing is resolved or looked up. False for NULL. The code is
   nk_shared_path_is_device (nk_shared_helpers.c), which the disc reader also calls. */
bool nk_platform_path_is_device(const char *path);

/* The raw environment values naming the user: the profile folder (USERPROFILE on Win32,
   HOME on POSIX) and the account name (USERNAME on Win32, USER on POSIX). NULL when unset.
   Not resolved, created or checked: callers that need the per-user folders use
   nk_platform_get_path. */
const char *nk_platform_env_home_dir(void);
const char *nk_platform_env_user_name(void);
/* Environment variable `name` in UTF-8, for a value that is a path. Win32 reads the wide
   environment, so a folder whose name is outside the ANSI code page arrives whole (the narrow
   getenv gives code-page bytes, which a UTF-8 path reader refuses or reads as '?'); POSIX gives
   the bytes as they are. Returns 1 with the value in `out` (an empty value included), 0 when the
   variable is unset (`out` empty), and -1 when it does not fit `cap` bytes or is not valid
   UTF-16 (`out` empty). */
int nk_platform_env_utf8(const char *name, char *out, size_t cap);
/* This machine's name in UTF-8 as the system reports it, whatever the environment says:
   gethostname on POSIX, GetComputerNameW on Win32. A desktop session on Linux or macOS often
   has no exported HOSTNAME, so a report's redaction asks here too (#5038). True with the name
   in `out`; false, `out` empty, when the system gives none or it does not fit `cap` bytes. */
bool nk_platform_machine_name_utf8(char *out, size_t cap);

/* This process's id (_getpid on Win32, getpid on POSIX). */
unsigned long nk_platform_process_id(void);

/* The client end of a named pipe another program on this PC serves: local IPC, never a
   network connection. Discord Rich Presence (#2259) talks to the Discord app through one.
   Win32: the named pipe <name> on this PC (the local pipe namespace only), opened for
   overlapped I/O so a write can give up and no read waits, at identification level only, so
   the program serving the pipe cannot act as this user. POSIX: unsupported; supported() is
   false and open fails. */
typedef struct {
    void *handle;  /* Win32: the pipe's HANDLE */
    bool open;
} NkLocalPipe;

bool nk_platform_local_pipe_supported(void);
/* Connect to the pipe `name` (no directory: "discord-ipc-0"). False, quietly, when nobody
   serves it or it is busy. */
bool nk_platform_local_pipe_open(NkLocalPipe *pipe, const char *name);
/* Write all `len` bytes within timeout_ms. False on a short write, a broken pipe or the
   timeout; the caller then closes the pipe. */
bool nk_platform_local_pipe_write(NkLocalPipe *pipe, const void *data, size_t len,
                                  unsigned timeout_ms);
/* Read what has already arrived, up to cap bytes, without waiting: the count read, 0 when
   nothing is waiting, -1 when the other end closed the pipe or it failed. */
long nk_platform_local_pipe_read(NkLocalPipe *pipe, void *buf, size_t cap);
/* Close it; safe on a zeroed or closed pipe. */
void nk_platform_local_pipe_close(NkLocalPipe *pipe);

/* Opening many files side by side. Microsoft Defender scans a file it holds no current verdict for
   when the file is opened, about 10 ms each on an NVMe SSD, and scans of different files run at the
   same time (#4813, #4820).
   nk_platform_file_open_threads: how many threads, at most `most`, to open `count` files on; 1 where
   more threads save nothing (few files, one processor, or not Win32).
   nk_platform_run_slots: calls run(ctx, slot) once for each slot below count and returns when every
   call has ended. With threads above 1 on Win32 the calls overlap, on that many threads, this one
   included; fewer when a thread cannot start. Elsewhere they run in turn on this thread. Returns the
   threads it started. */
size_t nk_platform_file_open_threads(size_t count, size_t most);
size_t nk_platform_run_slots(size_t count, size_t threads, void (*run)(void *ctx, size_t slot),
                             void *ctx);

/* The OS error code of the last failed nk_platform or nk_*_utf8 file call on this thread:
   GetLastError() on Win32, errno on POSIX. Read it straight after the failing call. */
int nk_platform_last_os_error(void);
/* Makes `os_error` the last one again, for a caller that reads it after a clean-up of its own. */
void nk_platform_set_last_os_error(int os_error);
/* The same for a C stream call (fopen, fwrite, fflush, fclose), which Win32 reports apart from
   GetLastError(); 0 when the call named none. Clear it just before the call: a call that works
   leaves an older error in place. */
void nk_platform_clear_stream_error(void);
int nk_platform_last_stream_error(void);
/* Whether an OS error code says that the disk, or the user's share of it, is full, or that a
   path is too long. */
bool nk_platform_os_error_is_disk_full(int os_error);
bool nk_platform_os_error_is_path_too_long(int os_error);
/* Whether the OS error code of a move or a delete that failed can mean that a program has the file, or
   a file in the folder, open. Win32: a sharing or lock violation, and access denied, which a folder's
   rename reports for an open file in it, but which can also be a missing permission. POSIX: never,
   since an open file stops neither there. */
bool nk_platform_os_error_is_held(int os_error);
/* The same for a file that could not be opened or read. Win32: a sharing or lock violation only, since
   access denied is then a missing permission. POSIX: never. */
bool nk_platform_os_error_is_open_elsewhere(int os_error);
/* Stops the calling thread for about this long: for a wait between tries, never on the UI thread. */
void nk_platform_pause(unsigned int milliseconds);
/* Whether it says that this account may not use the file or folder, or that it is on something
   that cannot be written. On Windows a folder opened as a file gives the same code. */
bool nk_platform_os_error_is_denied(int os_error);

/* The first system UI font file found (Win32: the open-source fonts in the per-user fonts
   folder, then %WINDIR%\Fonts; macOS and Linux: a short table of system font paths).
   False when none exists. */
bool nk_platform_find_system_ui_font(char *out_path, size_t max_len);

/* Make main's arguments UTF-8. Win32: the console's output code page becomes UTF-8 and argv
   is rebuilt from the UTF-16 command line (the narrow argv is in the ANSI code page); the
   new array lives until the process exits. POSIX arguments already are UTF-8 bytes: nothing
   changes. False, leaving both untouched, when the command line cannot be converted. */
bool nk_platform_init_utf8_main(int *argc, char ***argv);

/* Keep run-time library loads out of the current folder and PATH. Win32: every later
   LoadLibrary by bare name (SDL's vulkan-1.dll, a plug-in) searches only the executable's
   own folder, System32 and folders added with AddDllDirectory, so a DLL planted in the
   folder the program was started from, or anywhere on PATH, is never loaded. DLLs staged
   beside the executable (tools/stage_runtime_dlls.py) still load. The DLLs the executable
   imports are resolved by the loader before main and are unaffected. Call it first in main.
   POSIX: nothing to do (the dynamic loader never searches the current folder by default);
   true. False when Windows refuses the setting. */
bool nk_platform_harden_library_search(void);

/* Give a GUI program usable stdout and stderr. Win32 (a -mwindows program has no console):
   standard handles it was started with are kept; otherwise the streams go to the parent
   terminal's console when there is one, else to `fallback_log_name` in the NK_PATH_LOGS
   folder, rewritten each run, or added to while another process still writes to it (#5590).
   Both streams are then unbuffered, since the Windows CRT has no line buffering (#1303).
   POSIX streams already reach the terminal or the launcher's log: nothing changes, except on
   Android, where they reach only the system log
   (nk_platform_host_startup): a process there that the launcher gave no run log (the launcher
   itself) also copies them to `fallback_log_name` in the NK_PATH_LOGS folder, keeping the
   earlier runs' files beside it (nk_platform_rotate_log_files) and setting the file aside
   again each time it reaches 1 MiB. Call after nk_platform_set_app_data_dir_override. */
void nk_platform_setup_standard_streams(const char *fallback_log_name);

/* Keeps the last `keep` copies of the file at `path` (Android's own log, above).
   The oldest, <stem>.<keep><ext>, is removed, each <stem>.<n><ext> becomes <stem>.<n+1><ext>,
   and `path` becomes <stem>.1<ext>, where <ext> is the last component's extension
   (player-output.txt -> player-output.1.txt; a name with none, or a leading dot only, gets
   the number at its end). Copies that do not exist are skipped, so `path` is always free
   afterwards for the caller to create. keep 0 removes `path`. False when a name does not fit
   NK_MAX_PATH or an existing copy could not be moved or removed. */
bool nk_platform_rotate_log_files(const char *path, unsigned keep);

/* Android: apply the variables the activity set (NakagawaHost.nativeEnvironment: the launcher's
   NK_ANDROID_PID_FILE, NK_ANDROID_EXIT_FILE, SR_BOOT_EVENT_FILE, NK_ANDROID_APP_DIR and the rest)
   to this library's own C library, through jni_env, the JNIEnv of the calling Java thread. Java's
   Os.setenv reaches only the C library the app process runs on; an arm64 library under an ARM
   translation layer runs on another. A library Java loads does this in JNI_OnLoad; a title's
   library loaded by path (dlopen) gets no JNI_OnLoad, so its process start calls this first.
   Setting a variable again to the value it has changes nothing, so a second call is harmless.
   False, after an NK_ENV_IMPORT_FAILED line in the system log, when a variable could not be
   applied. Everywhere else it does nothing and returns true. */
bool nk_platform_android_import_environment(void *jni_env);

/* The library holds a key for a picked ISO. The URI stays in Android's private preferences. */
#define NK_DISC_DOCUMENT "/nk-disc/"

/* After a NUL at the offset, skips only a hole the file system confirms and returns the new offset;
   the stream stands there. A host or file system that can't tell gives the offset back. */
uint64_t nk_platform_skip_file_hole(FILE *file, uint64_t offset, uint64_t end);

/* NakagawaHost.openDisc errors. The package worker passes its reason by value.
   Recognise only these complete messages, without reopening the disc on the UI thread. */
static inline const char *nk_android_disc_advice(int fd) {
    if (fd == -2) return "The disc image may have moved or been deleted. Choose it again.";
    if (fd == -3) return "Nakagawa lost permission to read the disc image. Choose it again.";
    if (fd == -4) return "The SD card is unavailable. Put it back and try again.";
    if (fd < 0) return "Nakagawa couldn't read the original disc image. Check it or add the disc again.";
    return NULL;
}

static inline bool nk_android_disc_needs_picker(const char *reason) {
    if (!reason || !*reason) return false;
    for (int code = -1; code >= -4; --code)
        if (!strcmp(reason, nk_android_disc_advice(code))) return true;
    return false;
}

#if defined(__ANDROID__)
struct stat;
static inline bool nk_disc_document(const char *path) {
    return path && strncmp(path, NK_DISC_DOCUMENT, sizeof(NK_DISC_DOCUMENT) - 1u) == 0;
}
int nk_android_disc_stat(const char *path, struct stat *st);
int nk_android_open_disc(const char *key, const char *picked, int64_t expected);
const char *nk_android_disc_error(const char *path);
#else
static inline bool nk_disc_document(const char *path) {
    (void)path;
    return false;
}
static inline const char *nk_android_disc_error(const char *path) {
    (void)path;
    return NULL;
}
#endif

/* Android only, and defined only there: the Java string (a jstring local reference) for UTF-8
   `text`, through jni_env, the calling thread's JNIEnv. JNI's NewStringUTF wants Modified UTF-8 and
   does not check it, so text from native code goes through here instead (#5130). NULL when the text
   is not well-formed or Java has no memory for it, after an NK_JAVA_TEXT_REFUSED line in the system
   log that names the value by `what` ("argument 3"), never by its content; no Java exception is
   left pending, and errno is EILSEQ for text that is not well-formed, else ENOMEM. from_java also
   takes text Java gave through JNI's GetStringUTFChars, as SDL's strings are: Modified UTF-8 may
   write a character past U+FFFF as two surrogates. */
void *nk_platform_android_new_string(void *jni_env, const char *text, const char *what,
                                     bool from_java);

/* The SR_GPU_GE value a title gets when its launch names none: what in-app Play sets
   (nk_launch_start), and what a title started straight through Android's TitleActivity gets as its
   default (nk_android_title.c), so the two launch paths pick the same GE. */
#define NK_PLAY_GPU_GE "1"

/* Process start, for hosts whose application model needs it. Android: copy stdout and stderr to
   the system log under log_tag (and to NK_ANDROID_LOG_FILE when set), and make the folder the app
   unpacked its bundled files to (NK_ANDROID_APP_DIR) the working directory, which is where
   SDL_GetBasePath() points there. Everywhere else it does nothing and returns true. False when
   the Android folder is missing; the process can still run but finds no bundled files. */
bool nk_platform_host_startup(const char *log_tag);

/* Process end, for a process that ends without exit()'s cleanup (Android's title process, see
   android/app/src/main/cpp/nk_android_title.c). Android: flush stdout and stderr, and wait until
   nk_platform_host_startup's copy has written every line to the system log and the log file, so
   the last lines of a run are not lost; the streams go nowhere afterwards. Everywhere else it
   does nothing. */
void nk_platform_host_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* NK_PLATFORM_H */
#endif /* !NK_PLATFORM_IDENTITY_ONLY */

#ifndef NK_APP_IDENTITY_BLOCK
#define NK_APP_IDENTITY_BLOCK

/* The application's identity (#3395): the one place that says what this build is called and
 * which application the desktop, the installer and the per-user folders take it for.
 *
 * A build with neither setting is Nakagawa Recomp, and these defaults are its values.
 * tools/build_profile.py reads this block (the lines from APP-IDENTITY-DEFAULTS-BEGIN to -END)
 * for the Python tools, so the install staging, version-resource and installer tools (and the
 * installer's verifier) name no identity of their own.
 *
 * A renamed build sets APP_NAME and APP_ID (Makefile, CMakeLists.txt; docs/FORKING.md,
 * "Give your build its own name"). The build system validates the two and passes every macro
 * below except NK_APP_INSTALLER_GUID, which only the installer tools use, so a renamed build
 * never shares an ID, a shortcut, a folder or a stored login with a Nakagawa Recomp install:
 *   NK_APP_NAME           the display name: window captions, the shortcut, the installer.
 *   NK_APP_USER_MODEL_ID  APP_ID itself: the Windows AppUserModelID (taskbar group, shortcuts).
 *   NK_APP_DESKTOP_ID     APP_ID in lower case with '-' for '.': SDL's app identifier (the
 *                         Wayland app ID and X11 class), the .desktop entry's name, the Linux
 *                         cache and state folders, and the Linux folders from before #324.
 *   NK_APP_COMPACT_ID     APP_ID without its dots: the macOS folders from before #324 and the
 *                         name the stored RetroAchievements login is kept under.
 *   NK_APP_DATA_FOLDER    the per-user data folder's name (APP_ID in a renamed build).
 *   NK_APP_VULKAN_NAME    VkApplicationInfo.pApplicationName (APP_NAME in a renamed build).
 * NK_UPSTREAM_NAME never changes: the engine a renamed build is built on, for the OpenXR engine
 * name and wherever the upstream is credited. */
#if defined(NK_APP_NAME) || defined(NK_APP_USER_MODEL_ID) || defined(NK_APP_DESKTOP_ID) || \
    defined(NK_APP_COMPACT_ID) || defined(NK_APP_DATA_FOLDER) || defined(NK_APP_VULKAN_NAME)
#if !defined(NK_APP_NAME) || !defined(NK_APP_USER_MODEL_ID) || !defined(NK_APP_DESKTOP_ID) || \
    !defined(NK_APP_COMPACT_ID) || !defined(NK_APP_DATA_FOLDER) || !defined(NK_APP_VULKAN_NAME)
#error "APP_IDENTITY_INCOMPLETE: set APP_NAME and APP_ID in the build (Makefile or CMake) instead of defining NK_APP_* macros one at a time"
#endif
#define NK_APP_IDENTITY_RENAMED 1
/* The space of a display name, so the Makefile's define holds no space a shell would split
 * on: APP_NAME="My Port" arrives as "My"NK_APP_SP"Port". */
#define NK_APP_SP " "
#else
/* APP-IDENTITY-DEFAULTS-BEGIN */
#define NK_APP_NAME "Nakagawa Recomp"
#define NK_APP_USER_MODEL_ID "Nakagawa.Recomp"
#define NK_APP_DESKTOP_ID "nakagawa-recomp"
#define NK_APP_COMPACT_ID "NakagawaRecomp"
#define NK_APP_DATA_FOLDER "Nakagawa"
#define NK_APP_VULKAN_NAME "psp_recomp"
#define NK_APP_INSTALLER_GUID "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02"
/* APP-IDENTITY-DEFAULTS-END */
#endif
#define NK_UPSTREAM_NAME "Nakagawa Recomp"

#endif /* NK_APP_IDENTITY_BLOCK */
