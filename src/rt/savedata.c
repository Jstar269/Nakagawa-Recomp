// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* *
 * Save operations write real files under memstick/PSP/SAVEDATA/<gameName><saveName>/ next to
 * the executable (override the root with SR_MEMSTICK), the same layout PPSSPP and a real PSP
 * use, so saves can be copied between this build and PPSSPP. Field offsets and result codes
 * follow PPSSPP's SceUtilitySavedataParam (Core/Dialog/SavedataParam.h), including the
 * abortStatus word that comes before msFree, idList and fileList.
 *
 * Implemented modes: AUTOLOAD/LOAD/LISTLOAD read the data file back into dataBuf;
 * AUTOSAVE/SAVE/LISTSAVE write dataBuf plus PARAM.SFO and the icon/pic/snd blobs;
 * LIST enumerates this game's save directories; FILES lists a save's files; SIZES /
 * GETSIZE report the host Memory Stick's free space; the DELETE family removes a save directory.
 */

/* vfs_contained.h comes FIRST on purpose: on a strict-ISO POSIX build it must
 * select the feature profile before any system header is pulled in, otherwise
 * the descriptor-relative primitives it needs are hidden and the seam would
 * silently fall back to its fail-closed backend. */
#include "vfs_contained.h"
#include "replay_checkpoint.h" /* sr_savestate_user_write (#2146) */
#include "recomp.h"
#include "vfs_path.h"
#include "dialog_ui.h"      /* SaveListEntry: the rows the in-window list shows (#3389) */
#include "../core/nk_shared_helpers.h"
#include "../core/nk_psp_keystore.h"
#include "../core/nk_psp_savecrypt.h"
#include "../ui/nk_ui_text.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>

/* No by-name deletion primitive is defined here any more. Destructive
 * savedata paths go through the contained-delete seam, which anchors on a
 * trusted root; sd_unlink/sd_rmdir existed only for the pathname design
 * that seam replaced, and leaving them defined would invite its return. */
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define sd_mkdir(path) _mkdir(path)
#define sd_stricmp(a, b) _stricmp((a), (b))
#else
#include <strings.h>
#include <unistd.h>
#define sd_mkdir(path) mkdir((path), 0777)
#define sd_stricmp(a, b) strcasecmp((a), (b))
#endif

#ifdef _WIN32
#undef PATH_MAX
#define PATH_MAX SR_CD_HOST_PATH_MAX
#elif !defined(PATH_MAX)
#define PATH_MAX 4096
#endif

/* A savedata filename is ONE path component chosen by the guest. The old check
 * only refused separators and a bare "..", so Win32 normalization could still
 * redirect the name: ADS streams ("x:stream"), reserved devices ("NUL",
 * "COM5"), wildcards and trailing dot/space aliasing all passed. Delegation to
 * sr_vfs_is_safe_component closes every one of those routes for both this
 * filter and the directory-entry filters below. */
static int path_sanitize(const char *name) {
    if (!name || !*name) return 0;
    return sr_vfs_is_safe_component(name, strlen(name));
}

static int path_join(char *out, size_t cap, const char *dir, const char *name) {
    if (!path_sanitize(name)) { errno = EINVAL; return 0; }
    if (!nk_shared_path_join(out, cap, dir, name, '/', NK_SHARED_PATH_JOIN_ALWAYS,
                             NK_SHARED_PATH_REQUIRE_FIT |
                                 NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH)) {
        errno = ENAMETOOLONG;
        return 0;
    }
    return 1;
}

/* Bookkeeping names this runtime keeps inside the Memory Stick: a SAVE's staged temporaries,
 * the previous versions it keeps until it commits, its transaction record and the root lock
 * (see "the SAVE transaction" below). They all start ".nakagawa-", compared without case
 * because Win32 names are case-insensitive. No member, save directory or listing ever has one,
 * and every one of them is at least 16 bytes, longer than any savedata fileName (rd_cstr caps
 * it at 15), so a SAVE can never name one. A guest name with that prefix is refused. */
#define SAVEDATA_RESERVED_PREFIX ".nakagawa-"
static int savedata_is_reserved_name(const char *name) {
    static const char prefix[] = SAVEDATA_RESERVED_PREFIX;
    if (!name) return 0;
    for (size_t i = 0; i + 1u < sizeof(prefix); i++) {
        unsigned char c = (unsigned char)name[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (c != (unsigned char)prefix[i]) return 0;
    }
    return 1;
}

/* SceUtilitySavedataParam offsets */
enum {
    SDP_result    = 0x1c,
    SDP_mode      = 0x30,
    SDP_gameName  = 0x3c,   /* char[13] */
    SDP_saveName  = 0x4c,   /* char[20] */
    SDP_saveNameList = 0x60,
    SDP_fileName  = 0x64,   /* char[13] */
    SDP_dataBuf   = 0x74,
    SDP_dataBufSize = 0x78,
    SDP_dataSize  = 0x7c,
    SDP_sfoTitle  = 0x80,   /* char[0x80] */
    SDP_sfoSaveTitle = 0x100, /* char[0x80] */
    SDP_sfoDetail = 0x180,  /* char[0x400] */
    SDP_sfoParental = 0x580,
    SDP_icon0     = 0x584,  /* PspUtilitySavedataFileData: buf,bufSize,size,unk */
    SDP_icon1     = 0x594,
    SDP_pic1      = 0x5a4,
    SDP_snd0      = 0x5b4,
    SDP_msFree    = 0x5d0,
    SDP_msData    = 0x5d4,
    SDP_usedData  = 0x5d8,
    SDP_key       = 0x5dc,  /* the game's 16 bytes for its encrypted saves; only in a 0x600 block */
    SDP_idList    = 0x5f4,
    SDP_fileList  = 0x5f8,
    SDP_sizeInfo  = 0x5fc,
};
/* rd_cstr bound for fileName: the field's 13 bytes and a terminator, so a name that fills the
 * field never takes the padding after it. */
#define SDP_FILENAME_CAP 14

/* SceUtilitySavedataType (PPSSPP SavedataParam.h). The MAKEDATA/READDATA/WRITEDATA/ERASE
 * family (13-21) is the no-dialog "secure" API many games use for the actual save IO after
 * presenting their own UI; PPSSPP routes them to the same Save/Load/Delete actions.
 *
 * LIMITATION (#1387): a SAVE, the *SECURE modes included, writes unencrypted files, and PARAM.SFO's
 * SAVEDATA_PARAMS stays zero, which marks the save as not encrypted. A save that a PSP or another
 * program encrypted (modes 1, 3 and 5) is read with the game's key at offset 0x5dc (#2577, "an
 * encrypted save" below); a SAVE over one writes the whole save unencrypted and keeps the encrypted
 * files. DELETE and ERASE leave such a save as it is, and so does everything that meets another
 * mode or a PARAM.SFO that cannot be read (savedata_encrypted).
 */
enum { SD_AUTOLOAD=0, SD_AUTOSAVE=1, SD_LOAD=2, SD_SAVE=3, SD_LISTLOAD=4, SD_LISTSAVE=5,
       SD_LISTDELETE=6, SD_LISTALLDELETE=7, SD_SIZES=8, SD_AUTODELETE=9, SD_DELETE=10,
       SD_LIST=11, SD_FILES=12, SD_MAKEDATASECURE=13, SD_MAKEDATA=14, SD_READDATASECURE=15,
       SD_READDATA=16, SD_WRITEDATASECURE=17, SD_WRITEDATA=18, SD_ERASESECURE=19,
       SD_ERASE=20, SD_DELETEDATA=21, SD_GETSIZE=22 };

#define ERR_LOAD_NO_DATA    0x80110307u
#define ERR_LOAD_NOT_FOUND  0x80110309u
#define ERR_DELETE_NO_DATA  0x80110347u
#define ERR_RW_NO_DATA      0x80110327u
#define ERR_RW_NOT_FOUND    0x80110329u
#define ERR_RW_MS_FULL      0x80110323u
#define ERR_SIZES_NO_DATA   0x801103C7u   /* SIZES on a save that doesn't exist yet (PPSSPP) */
/* LOAD_DATA_BROKEN (PPSSPP Core/HLE/ErrorCodes.h).  PPSSPP's LoadNotCryptedSave
 * (Core/Dialog/SavedataParam.cpp, revision d40137a0) returns it in LOAD and
 * READDATA modes alike when the save data is larger than the guest buffer.
 * UNMEASURED: no PSP capture shows which code firmware returns for that case. */
#define ERR_LOAD_DATA_BROKEN_UNMEASURED 0x80110306u
/* A save directory without its PARAM.SFO, with or without other files: LOAD, AUTOLOAD and
 * LISTLOAD report LOAD_DATA_BROKEN, and READDATA, READDATASECURE, FILES, ERASE and
 * ERASESECURE report RW_DATA_BROKEN, before the data file is looked at (pspautotests
 * tests/utility/savedata loadbroken and deletebroken, revision 26a3dd01, recorded on a PSP). */
#define ERR_LOAD_DATA_BROKEN 0x80110306u
#define ERR_RW_DATA_BROKEN   0x80110326u

/* SceUtilitySavedataParam: bind result (offset 0x34, after mode). PPSSPP sets 1021 on every
 * successful load -- "PSP always responds this and this unlocks some games". */
#define SDP_bind 0x34

/* The savedata utility counts the Memory Stick in 32 KiB sectors: on a PSP a
 * GETSIZE reports sectorSize 0x8000 (pspautotests tests/utility/savedata/
 * getsize.expected, revision 2ed7c9c5). */
#define CLUSTER 0x8000u

/* Host-volume failures. Neither code is measured on a PSP; the names and values
 * are PPSSPP's (Core/HLE/ErrorCodes.h). SIZES (8) uses its own family's access
 * error; GETSIZE (22) belongs to the MAKEDATA/READDATA/WRITEDATA family, which
 * has no access error, so it reports the stick as unavailable. */
#define ERR_SIZES_ACCESS_ERROR_UNMEASURED 0x801103C5u
#define ERR_RW_NO_MEMSTICK_UNMEASURED     0x80110321u

/* Failures this runtime reports by name, with PPSSPP's codes (Core/HLE/ErrorCodes.h, revision
 * c9e2afb6). UNMEASURED: no PSP capture shows which code firmware returns in these cases.
 * An I/O, recovery or lock failure is an access error, and only a full volume is reported as a
 * full Memory Stick: "full" makes a game ask the player to delete saves. */
#define ERR_SAVE_NOSPACE_UNMEASURED       0x80110383u
#define ERR_SAVE_ACCESS_ERROR_UNMEASURED  0x80110385u
#define ERR_SAVE_PARAM_UNMEASURED         0x80110388u
#define ERR_LOAD_ACCESS_ERROR_UNMEASURED  0x80110305u
#define ERR_DELETE_ACCESS_ERROR_UNMEASURED 0x80110345u
#define ERR_RW_BAD_PARAMS_UNMEASURED      0x80110328u
#define ERR_SIZES_PARAM_UNMEASURED        0x801103C8u
#define ERR_TYPE_UNMEASURED               0x80110300u   /* SAVEDATA_ERROR_TYPE: no such mode */
/* The common-block result of a dialog the person cancelled (SCE_UTILITY_DIALOG_RESULT_CANCEL,
 * as PPSSPP's PSPSaveDialog writes it on cancel). */
#define SAVEDATA_DIALOG_RESULT_CANCEL     1u

/* src/rt/hle_data.c: free bytes of the Memory Stick card, as the capacity devctl reports them
 * (always below 2^31). 0 = query failed. */
int sr_hle_memstick_free_bytes(uint64_t *free_bytes);
/* src/rt/hle_io.c: whether a file growing from old_end to new_end bytes fits the card (#3745):
 * 1 it fits, 0 it does not, -1 the Memory Stick folder could not be read. */
int io_memstick_card_admits(uint64_t old_end, uint64_t new_end, uint64_t *need_clusters,
                            uint64_t *free_clusters);
/* src/rt/hle_io.c: what the stick's files occupy is changing, so the next question about the free
 * space counts again. */
void io_memstick_changed(void);

/* PPSSPP's savedata model keeps file-list requests within 99 entries.  The
 * PSP GETSIZE structure has no separate array-capacity field, so this existing
 * savedata count contract is the semantic ceiling for both entry arrays here,
 * rather than an arbitrary time-based loop cap. */
#define SAVEDATA_MAX_FILE_ENTRIES 99u
#define SAVEDATA_SIZE_ENTRY_BYTES 24u
#define SAVEDATA_SIZE_INFO_BYTES 60u

static void rd_cstr(uint32_t addr, char *out, int max) {
    int i = 0;
    if (max <= 0) return;
    if (addr) for (; i < max - 1; i++) {
        uint8_t c = MEM_R8(addr + (uint32_t)i);
        if (!c) break;
        out[i] = (char)c;
    }
    out[i] = 0;
}

static const char *ms_root(void) {
    return sr_ms0_root();
}

/* `save_dir` and the utility preparation paths are built from the same
 * operator-configured root.  This helper only recovers their already-known
 * root-relative spelling for descriptor traversal; it is not a string-prefix
 * containment check and no host operation is performed on its result. */
static int savedata_root_relative(const char *path, char *out, size_t cap) {
    const char *root = ms_root();
    size_t root_len = strlen(root);
    size_t path_len = path ? strlen(path) : 0;
    /* A root spelled with a trailing separator ("memstick/", the documented default form)
     * joins without a second one, so the separator after the root is its own last byte. */
    const int root_ends_in_separator =
        root_len > 0 && (root[root_len - 1u] == '/' || root[root_len - 1u] == '\\');
    if (!path || !out || cap == 0 || root_len == 0 || path_len <= root_len ||
        strncmp(path, root, root_len) != 0 ||
        (!root_ends_in_separator && path[root_len] != '/' && path[root_len] != '\\')) {
        return 0;
    }
    const char *rel = path + root_len;
    while (*rel == '/' || *rel == '\\') rel++;
    size_t rel_len = strlen(rel);
    if (rel_len == 0 || rel_len >= cap || !sr_cd_rel_is_acceptable(rel)) return 0;
    memcpy(out, rel, rel_len + 1u);
    return 1;
}

#ifdef _WIN32
/* Canonical identity of the memory-stick root for this process. The bare root
 * directory is created here on purpose (documented F114-4 side effect); every
 * deeper component is owned by sr_vfs_mkdirs_contained. */
static int ms_canonical_root(wchar_t *out, size_t cap) {
    return sr_vfs_canonical_root(ms_root(), out, cap);
}
#endif

static int savedata_root(char *out, size_t cap) {
    if (sr_ms0_resolve(ms_root(), "PSP/SAVEDATA", out, cap, '/')) return 1;
    fprintf(stderr, "savedata: cannot use the Memory Stick save folder (limit %zu bytes)\n", cap - 1u);
    return 0;
}

static int dir_exists(const char *dir);
static int mkdirs(const char *path) {
    if (!dir_exists(path)) sr_savestate_user_write("savedata-mkdir");
#ifdef _WIN32
    /* F114-2 ordering: resolve the canonical ROOT first, then create owned
     * components top-down with a containment verdict before anything deeper is
     * created. A junction pre-planted mid-path is rejected before it can
     * redirect a single CreateDirectory below it. The helper receives only the
     * owned tail below the root, so the operator-configured ancestors are
     * never created or rewritten here. */
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!ms_canonical_root(canonical_root, sizeof(canonical_root)/sizeof(wchar_t)))
        return 0;
    /* The prefix is checked first: it also proves the path is at least as long as the root,
     * so the tail below never starts past the path's terminator. */
    size_t root_len = strlen(ms_root());
    if (strncmp(path, ms_root(), root_len) != 0) return 0;
    const char *tail = path + root_len;
    while (*tail == '/' || *tail == '\\') tail++;
    return sr_vfs_mkdirs_contained(tail, canonical_root);
#else
#if (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(path, rel, sizeof(rel))) return 0;
    /* The configured root is operator-owned, and creating that bare root is
     * the existing savedata preparation side effect.  All guest-named
     * components below it are still created only through descriptor-relative
     * mkdirat/openat traversal. */
#ifndef SR_CD_BACKEND_3DS
    if (mkdir(ms_root(), 0777) != 0 && errno != EEXIST) return 0;
#endif
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    sr_cd_status st = sr_cd_mkdirs(&root, rel);
    sr_cd_root_close(&root);
    return st == SR_CD_OK;
#else
    /* An unsupported host must not fall back to pathname mkdir(). */
    (void)path;
    return 0;
#endif
#endif
}

/* Utility dialogs that do not perform a savedata operation still expect the memory-stick
 * hierarchy to exist. Keep that host policy here rather than duplicating Windows/POSIX path
 * handling in hle.c. mkdirs() treats an already-existing directory as success, so concurrent
 * utility workers can safely converge on the same roots. */
uint32_t sr_savedata_prepare_utility(unsigned kind) {
    char path[PATH_MAX];
    const char *leaf;
    switch (kind) {
        case 1: leaf = "PSP/SAVEDATA"; break; /* gamedata-install persistence */
        default: return 0x80110004u;           /* SCE_ERROR_UTILITY_INVALID_PARAM */
    }
    if (snprintf(path, sizeof(path), "%s/%s", ms_root(), leaf) >= (int)sizeof(path))
        return 0x80110004u;
    return mkdirs(path) ? 0u : 0x80110001u;
}

/* The save directory's name, gameName followed by saveName. It is the JOINED name that reaches
 * the host, so that is what the component rules judge: "NU" + "L" is the device alias "NUL",
 * while a saveName such as "AUX" after a gameName is an ordinary name. Each part only has to be
 * free of separators and dot segments, and gameName must not be empty. Bookkeeping names
 * (".nakagawa-...") are never a save directory. */
static int save_leaf(char *out, size_t cap, const char *game, const char *save) {
    if (!game || !*game || !sr_cd_component_is_generic(game, strlen(game))) return 0;
    if (save && *save && !sr_cd_component_is_generic(save, strlen(save))) return 0;
    int n = snprintf(out, cap, "%s%s", game, save ? save : "");
    return n > 0 && (size_t)n < cap && sr_cd_component_is_generic(out, (size_t)n) &&
           sr_vfs_is_safe_component(out, (size_t)n) && !savedata_is_reserved_name(out);
}

/* memstick/PSP/SAVEDATA/<gameName><saveName> — resolved through the shared
 * sr_ms0_resolve so savedata and ordinary sceIo* agree on one host path. Returns 0, with `out`
 * empty, for a name no save directory can have: the caller refuses the request by name. (A
 * fallback to one shared PSP/SAVEDATA/INVALID directory would let unrelated refused requests
 * save over and load each other's data.) */
static int save_dir(char *out, int cap, const char *game, const char *save) {
    char leaf[64], guest[96];
    out[0] = '\0';
    if (!save_leaf(leaf, sizeof(leaf), game, save)) return 0;
    if (snprintf(guest, sizeof(guest), "PSP/SAVEDATA/%s", leaf) >= (int)sizeof(guest)) return 0;
    if (!sr_ms0_resolve(ms_root(), guest, out, (size_t)cap, '/')) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

/* Root-RELATIVE form of the same location: "PSP/SAVEDATA/<gameName><saveName>".
 * The contained-delete seam anchors on the trusted root itself and walks this
 * relative path component by component, so destructive savedata operations
 * never hand a host a re-resolvable absolute pathname.
 *
 * Like save_dir this validates the CONCATENATION as one component (save_leaf):
 * "NU" and "L" are each a safe component but "NUL" is a device alias, and it is
 * the joined name that reaches the host. */
static int save_rel(char *out, size_t cap, const char *game, const char *save) {
    char leaf[64];
    if (!save_leaf(leaf, sizeof(leaf), game, save)) return 0;
    int n = snprintf(out, cap, "PSP/SAVEDATA/%s", leaf);
    return n > 0 && (size_t)n < cap;
}

static int sdlog(void) { static int v = -1; if (v < 0) v = getenv("SR_DLGLOG") ? 1 : 0; return v; }

/* Up to `cap` bytes of a member into `data` (a non-empty buffer), *size the bytes read. A caller
 * that needs a whole file and its size from one open uses host_read_exact. */
static int host_read_file(const char *dir, const char *name, uint8_t *data, uint32_t cap,
                          uint32_t *size) {
    if (!data || !cap || !path_sanitize(name)) { errno = EINVAL; return 0; }
#ifdef _WIN32
    char path[PATH_MAX];
    if (!path_join(path, sizeof(path), dir, name)) return 0;
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!ms_canonical_root(canonical_root, sizeof(canonical_root)/sizeof(wchar_t)))
        return 0;
    HANDLE h;
    if (!sr_vfs_open_contained_utf8(path, GENERIC_READ, FILE_ATTRIBUTE_NORMAL,
                                    OPEN_EXISTING, canonical_root, &h))
        return 0;
    DWORD bytes_read = 0;
    BOOL ok = ReadFile(h, data, (DWORD)cap, &bytes_read, NULL);
    CloseHandle(h);
    if (size) *size = (uint32_t)bytes_read;
    return ok ? 1 : 0;
#else
#if (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(dir, rel, sizeof(rel))) return 0;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    FILE *f = NULL;
    sr_cd_status st = sr_cd_open_file(&root, rel, name, SR_CD_FILE_READ, &f);
    sr_cd_root_close(&root);
    if (st != SR_CD_OK || !f) return 0;
    uint32_t n = (uint32_t)fread(data, 1, cap, f);
    int ok = !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (size) *size = n;
    return ok;
#else
    return 0;
#endif
#endif
}

/* Test builds only: every file with this name reports this modification time, as a host file
 * system that stores 64-bit seconds (tmpfs, btrfs) can, whatever the test host's own file system
 * keeps (#3426). An empty name turns it off. */
#ifdef SR_HLE_THREAD_SELFTEST
static char s_sd_mtime_name[64];
static int64_t s_sd_mtime_value;
void sr_savedata_test_mtime(const char *name, int64_t when) {
    snprintf(s_sd_mtime_name, sizeof(s_sd_mtime_name), "%s", name ? name : "");
    s_sd_mtime_value = when;
}
#endif

static int64_t sd_reported_mtime(const char *name, int64_t when) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_sd_mtime_name[0] && !strcmp(name, s_sd_mtime_name)) return s_sd_mtime_value;
#endif
    (void)name;
    return when;
}

/* One regular file's size and modification time (seconds since 1970-01-01 UTC), through the
 * same contained routes as host_read_file. A link, directory or special file is refused, so a
 * listing never reports an object outside the save directory. */
static int host_file_stat(const char *dir, const char *name, uint64_t *size, int64_t *mtime) {
    if (!path_sanitize(name)) return 0;
#ifdef _WIN32
    char path[PATH_MAX];
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!path_join(path, sizeof(path), dir, name) ||
        !ms_canonical_root(canonical_root, sizeof(canonical_root) / sizeof(wchar_t)))
        return 0;
    HANDLE h;
    if (!sr_vfs_open_contained_utf8(path, FILE_READ_ATTRIBUTES,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                    OPEN_EXISTING, canonical_root, &h))
        return 0;
    BY_HANDLE_FILE_INFORMATION info;
    int ok = GetFileInformationByHandle(h, &info) &&
             !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    CloseHandle(h);
    if (!ok) return 0;
    ULARGE_INTEGER ft;
    ft.LowPart = info.ftLastWriteTime.dwLowDateTime;
    ft.HighPart = info.ftLastWriteTime.dwHighDateTime;
    if (size) *size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    if (mtime) *mtime = sd_reported_mtime(name, (int64_t)(ft.QuadPart / 10000000u) - 11644473600);
    return 1;
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(dir, rel, sizeof(rel))) return 0;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    FILE *f = NULL;
    sr_cd_status st = sr_cd_open_file(&root, rel, name, SR_CD_FILE_READ, &f);
    sr_cd_root_close(&root);
    if (st != SR_CD_OK || !f) return 0;
    struct stat info;
    int ok = fstat(fileno(f), &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) return 0;
    if (size) *size = (uint64_t)info.st_size;
    if (mtime) *mtime = sd_reported_mtime(name, (int64_t)info.st_mtime);
    return 1;
#else
    (void)dir; (void)size; (void)mtime;
    return 0;
#endif
}

/* Test builds only: every host allocation made through sd_alloc that is larger than `largest`
 * bytes fails, as on a small or fragmented heap (#4163). SIZE_MAX turns it off. */
#ifdef SR_HLE_THREAD_SELFTEST
static size_t s_sd_alloc_largest = SIZE_MAX;
static size_t s_sd_alloc_expected;      /* 0: any size is accepted */
static size_t s_sd_alloc_last;          /* the size of the last request, 0 before any */
static unsigned s_sd_alloc_unexpected;  /* requests refused for their size */
void sr_savedata_test_alloc_limit(size_t largest) {
    s_sd_alloc_largest = largest;
}
/* Test builds only: from now on a request of any size other than `bytes` (0: any size) is
 * refused and counted before anything is read into it, and every request's size is recorded, so
 * a test pins the exact size without ever reading a file into a buffer of the wrong size. */
void sr_savedata_test_alloc_expect(size_t bytes) {
    s_sd_alloc_expected = bytes;
    s_sd_alloc_last = 0;
    s_sd_alloc_unexpected = 0;
}
size_t sr_savedata_test_alloc_last(void) {
    return s_sd_alloc_last;
}
unsigned sr_savedata_test_alloc_unexpected(void) {
    return s_sd_alloc_unexpected;
}
#endif

/* A host buffer for file bytes read from the Memory Stick; NULL when the host has no memory. */
static void *sd_alloc(size_t bytes) {
#ifdef SR_HLE_THREAD_SELFTEST
    s_sd_alloc_last = bytes;
    if (s_sd_alloc_expected && bytes != s_sd_alloc_expected) {
        ++s_sd_alloc_unexpected;
        return NULL;
    }
    if (bytes > s_sd_alloc_largest) return NULL;
#endif
    return malloc(bytes ? bytes : 1u);
}

/* host_read_whole's results. */
enum {
    HOST_READ_FAILED = 0,       /* no usable file: a read came back short, or its size is unusable */
    HOST_READ_OK = 1,           /* *size the file's size, the bytes read */
    HOST_READ_TOO_LARGE = 2,    /* nothing read, *size the real size */
    HOST_READ_NO_MEMORY = 3,    /* the host could not allocate *size bytes: nothing read */
    HOST_READ_NOT_FOUND = 4,    /* there is no such file */
    HOST_READ_NO_ACCESS = 5     /* something has that name, but the host cannot open or read it */
};

#ifdef _WIN32
static int save_dir_state(const char *dir);     /* below, with the modes */
#endif

/* A whole regular file read through ONE contained open, so the size checked against the guest's
 * buffer is the size of the bytes read. With `alloc_out` NULL the bytes go to `data`; otherwise
 * `data` must be NULL and, once the open has measured the file, a buffer of exactly its size is
 * allocated and returned in *alloc_out (the caller frees it), so a small file never needs a
 * buffer of `cap` bytes (#4163). */
static int host_read_whole(const char *dir, const char *name, uint8_t *data, uint32_t cap,
                           uint8_t **alloc_out, uint32_t *size) {
    if (alloc_out) *alloc_out = NULL;
    if (!path_sanitize(name)) return HOST_READ_FAILED;
#ifdef _WIN32
    char path[PATH_MAX];
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!path_join(path, sizeof(path), dir, name) ||
        !ms_canonical_root(canonical_root, sizeof(canonical_root) / sizeof(wchar_t)))
        return HOST_READ_NO_ACCESS;
    HANDLE h;
    /* The open keeps no reason, so a refused one is looked up by name, only to say whether
     * anything is there: a name that cannot be looked up counts as there. */
    if (!sr_vfs_open_contained_utf8(path, GENERIC_READ, FILE_ATTRIBUTE_NORMAL, OPEN_EXISTING,
                                    canonical_root, &h))
        return save_dir_state(path) == 0 ? HOST_READ_NOT_FOUND : HOST_READ_NO_ACCESS;
    LARGE_INTEGER sz;
    int ok = GetFileSizeEx(h, &sz);
    int result = ok ? HOST_READ_FAILED : HOST_READ_NO_ACCESS;
    if (ok && sz.QuadPart >= 0 && sz.QuadPart <= UINT32_MAX) {
        *size = (uint32_t)sz.QuadPart;
        if (*size > cap) {
            result = HOST_READ_TOO_LARGE;
        } else if (alloc_out && !(data = (uint8_t *)sd_alloc(*size))) {
            result = HOST_READ_NO_MEMORY;
        } else {
            uint32_t got = 0;
            DWORD n = 1;
            while (ok && n && got < *size) {
                n = 0;
                ok = ReadFile(h, data + got, *size - got, &n, NULL);
                got += ok ? n : 0;
            }
            result = !ok ? HOST_READ_NO_ACCESS : got == *size ? HOST_READ_OK : HOST_READ_FAILED;
        }
    }
    CloseHandle(h);
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(dir, rel, sizeof(rel))) return HOST_READ_FAILED;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return HOST_READ_NO_ACCESS;
    FILE *f = NULL;
    sr_cd_status st = sr_cd_open_file(&root, rel, name, SR_CD_FILE_READ, &f);
    sr_cd_root_close(&root);
    if (st == SR_CD_NOT_FOUND) return HOST_READ_NOT_FOUND;
    if (st != SR_CD_OK || !f) return HOST_READ_NO_ACCESS;
    struct stat info;
    int result = HOST_READ_FAILED;
    if (fstat(fileno(f), &info) != 0) {
        result = HOST_READ_NO_ACCESS;
    } else if (S_ISREG(info.st_mode) && info.st_size >= 0 && (uint64_t)info.st_size <= UINT32_MAX) {
        *size = (uint32_t)info.st_size;
        if (*size > cap) result = HOST_READ_TOO_LARGE;
        else if (alloc_out && !(data = (uint8_t *)sd_alloc(*size))) result = HOST_READ_NO_MEMORY;
        else if (!*size || fread(data, 1, *size, f) == *size) result = HOST_READ_OK;
        else result = ferror(f) ? HOST_READ_NO_ACCESS : HOST_READ_FAILED;
    }
    if (fclose(f) != 0 && result == HOST_READ_OK) result = HOST_READ_FAILED;
#else
    (void)dir; (void)cap; (void)size;
    int result = HOST_READ_FAILED;
#endif
    if (alloc_out) {
        if (result == HOST_READ_OK) *alloc_out = data;
        else free(data);
    }
    return result;
}

/* host_read_whole into a buffer the caller owns, with its results (never HOST_READ_NO_MEMORY). */
static int host_read_exact(const char *dir, const char *name, uint8_t *data, uint32_t cap,
                           uint32_t *size) {
    return host_read_whole(dir, name, data, cap, NULL, size);
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void free_names(char **names, size_t count) {
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* Directory listing and status by path. Every path here starts with the Memory Stick root,
 * which is UTF-8 on every host (sr_ms0_root). Windows' narrow CRT calls would read it in the
 * ANSI code page, so a root with a character outside ASCII (a user name in a per-user path)
 * would name another folder or none; that host lists and stats through the wide calls.
 *
 * A listing ends at sd_host_dir_next's NULL. A read that fails partway also returns NULL, with
 * the host's errno in SdHostDir.error, so a caller tells a complete listing from a short one and
 * never takes the short one for the whole directory (#3408). */

/* Test builds only: a directory read that fails partway (#3408). The listing number `listing`
 * (0 the next one) of a directory whose last path component is `leaf` fails after `after`
 * reads, "." and ".." included: the read returns NULL with errno EIO, as a host read that fails
 * does. A NULL leaf turns it off. */
#ifdef SR_HLE_THREAD_SELFTEST
static char s_sd_dir_fault_leaf[64];
static int s_sd_dir_fault_listing, s_sd_dir_fault_after;
void sr_savedata_test_dir_read_error(const char *leaf, int listing, int after) {
    snprintf(s_sd_dir_fault_leaf, sizeof(s_sd_dir_fault_leaf), "%s", leaf ? leaf : "");
    s_sd_dir_fault_listing = listing;
    s_sd_dir_fault_after = after;
}
/* The read after which a listing of `path` fails, or -1. */
static int sd_dir_fault_arm(const char *path) {
    const char *leaf = strrchr(path, '/');
    leaf = leaf ? leaf + 1 : path;
    if (!s_sd_dir_fault_leaf[0] || strcmp(leaf, s_sd_dir_fault_leaf) != 0) return -1;
    return s_sd_dir_fault_listing-- == 0 ? s_sd_dir_fault_after : -1;
}
/* 1, with errno EIO, when the read about to be made is the one that fails. */
static int sd_dir_fault_due(int fault_after, int *reads) {
    if (fault_after < 0 || (*reads)++ < fault_after) return 0;
    errno = EIO;
    return 1;
}
#else
#define sd_dir_fault_arm(path) (-1)
#define sd_dir_fault_due(fault_after, reads) 0
#endif

#ifdef _WIN32
typedef struct SdHostDir {
    SrVfsListing listing;
    int error;                      /* errno of a read that failed, 0 */
    int fault_after, reads;         /* the test seam above */
    char name[MAX_PATH * 3 + 1];
} SdHostDir;

static int sd_host_dir_open(SdHostDir *h, const char *path) {
    h->error = 0;
    h->fault_after = sd_dir_fault_arm(path);
    h->reads = 0;
    return sr_vfs_listing_open(&h->listing, path);
}

static const char *sd_host_dir_next(SdHostDir *h) {
    for (;;) {
        if (sd_dir_fault_due(h->fault_after, &h->reads)) {
            h->error = EIO;
            return NULL;
        }
        const wchar_t *name = sr_vfs_listing_next(&h->listing, &h->error);
        if (!name) return NULL;
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, -1, h->name,
                                (int)sizeof(h->name), NULL, NULL) > 0)
            return h->name;
    }
}

static void sd_host_dir_close(SdHostDir *h) {
    sr_vfs_listing_close(&h->listing);
}

/* 1 when `path` exists (followed as stat follows it), with its type and modification time. */
static int sd_host_stat(const char *path, int *is_dir, int64_t *mtime) {
    wchar_t *wpath = sr_vfs_utf8_to_wide_slashes(path, NULL);
    struct _stat64 st;
    int ok = wpath && _wstat64(wpath, &st) == 0;
    free(wpath);
    if (!ok) return 0;
    if (is_dir) *is_dir = (st.st_mode & _S_IFMT) == _S_IFDIR;
    if (mtime) *mtime = (int64_t)st.st_mtime;
    return 1;
}
#else
#ifdef SR_CD_BACKEND_POSIX_AT
/* Directly after a lookup of `path` by name failed: 1 when that was ENOENT and an object below the
 * root answers to the path in other letter case, whose path is then in `out`. The contained
 * operations below find a save that way (sr_cd__at_find), so the lookups by name must too. */
static int sd_host_respell(const char *path, char *out, size_t cap) {
    if (errno != ENOENT) return 0;
    char rel[SR_CD_REL_MAX], spelled[SR_CD_REL_MAX];
    sr_cd_root root;
    int ok = 0;
    if (savedata_root_relative(path, rel, sizeof(rel)) &&
        sr_cd_root_open(ms_root(), &root) == SR_CD_OK) {
        ok = sr_cd_spell(&root, rel, spelled) == SR_CD_OK &&
             (size_t)snprintf(out, cap, "%s/%s", ms_root(), spelled) < cap;
        sr_cd_root_close(&root);
    }
    if (!ok) errno = ENOENT;
    return ok;
}
#else
static int sd_host_respell(const char *path, char *out, size_t cap) {
    (void)path;
    (void)out;
    (void)cap;
    return 0;
}
#endif

typedef struct SdHostDir {
    DIR *d;
    int error;                      /* errno of a read that failed, 0 */
    int fault_after, reads;         /* the test seam above */
} SdHostDir;

static int sd_host_dir_open(SdHostDir *h, const char *path) {
    h->error = 0;
    h->fault_after = sd_dir_fault_arm(path);
    h->reads = 0;
#ifdef SR_CD_BACKEND_3DS
    h->d = NULL;
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(path, rel, sizeof(rel))) return 0;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    sr_cd_status st = sr_cd_fat_opendir(&root, rel, &h->d);
    sr_cd_root_close(&root);
    return st == SR_CD_OK;
#else
    char spelled[PATH_MAX];
    h->d = opendir(path);
    if (!h->d && sd_host_respell(path, spelled, sizeof(spelled))) h->d = opendir(spelled);
    return h->d != NULL;
#endif
}

/* The next entry's name. NULL at the end, or with h->error set when the read fails: readdir
 * returns NULL for both and sets errno only for a failure. */
static const char *sd_host_dir_next(SdHostDir *h) {
    errno = 0;
    struct dirent *de = sd_dir_fault_due(h->fault_after, &h->reads) ? NULL : readdir(h->d);
    if (!de) h->error = errno;
    return de ? de->d_name : NULL;
}

static void sd_host_dir_close(SdHostDir *h) {
    closedir(h->d);
}

static int sd_host_stat(const char *path, int *is_dir, int64_t *mtime) {
    struct stat st;
#ifdef SR_CD_BACKEND_3DS
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(path, rel, sizeof(rel))) return 0;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    sr_cd_status status = sr_cd_fat_stat(&root, rel, &st);
    sr_cd_root_close(&root);
    if (status != SR_CD_OK) return 0;
#else
    char spelled[PATH_MAX];
    if (stat(path, &st) != 0 &&
        !(sd_host_respell(path, spelled, sizeof(spelled)) && stat(spelled, &st) == 0))
        return 0;
#endif
    if (is_dir) *is_dir = S_ISDIR(st.st_mode);
    if (mtime) *mtime = (int64_t)st.st_mtime;
    return 1;
}
#endif

/* 1 when `path` is a directory (followed as stat follows it). */
static int sd_host_is_dir(const char *path) {
    int is_dir = 0;
    return sd_host_stat(path, &is_dir, NULL) && is_dir;
}

/* The entry names of one host directory, sorted bytewise, without "." and ".." and without
 * bookkeeping names. A PSP lists a FAT directory in its own entry order, which a host folder
 * cannot reproduce, and host readdir order differs between file systems (#1387). Returns 0, and
 * no names, when the directory cannot be opened or read in full. */
static int savedata_sorted_names(const char *dir, char ***names_out, size_t *count_out) {
    *names_out = NULL;
    *count_out = 0;
    SdHostDir d;
    if (!sd_host_dir_open(&d, dir)) return 0;
    char **names = NULL;
    size_t count = 0, cap = 0;
    int ok = 1;
    const char *entry;
    while ((entry = sd_host_dir_next(&d)) != NULL) {
        if (!strcmp(entry, ".") || !strcmp(entry, "..") || savedata_is_reserved_name(entry))
            continue;
        if (count == cap) {
            size_t grown_cap = cap ? cap * 2u : 16u;
            char **grown = (char **)realloc(names, grown_cap * sizeof(*names));
            if (!grown) { ok = 0; break; }
            names = grown;
            cap = grown_cap;
        }
        size_t len = strlen(entry);
        char *copy = (char *)malloc(len + 1u);
        if (!copy) { ok = 0; break; }
        memcpy(copy, entry, len + 1u);
        names[count++] = copy;
    }
    if (ok && d.error) {
        fprintf(stderr, "savedata: reading the directory %s failed after %zu names (errno=%d); "
                "refusing a short listing\n", dir, count, d.error);
        ok = 0;
    }
    sd_host_dir_close(&d);
    if (!ok) {
        free_names(names, count);
        return 0;
    }
    if (count) qsort(names, count, sizeof(*names), cmp_names);
    *names_out = names;
    *count_out = count;
    return 1;
}

/* A save directory's time (see "save times"): its PARAM.SFO's modification time, else its own.
 * Callers pass only a directory dir_exists accepted (contained, not a link). */
static int64_t savedata_save_time(const char *dir) {
    int64_t when = 0;
    if (host_file_stat(dir, "PARAM.SFO", NULL, &when)) return when;
    return sd_host_stat(dir, NULL, &when) ? when : 0;
}

static int dir_exists(const char *dir);     /* below, with the modes */
static int is_system_file(const char *n);  /* below, with FILES */

/* ---- the SAVE transaction (#1387) ---------------------------------------------------------
 *
 * One SAVE replaces up to six member files of one save directory -- the data file, PARAM.SFO
 * and the ICON0, ICON1, PIC1 and SND0 blobs; over an encrypted save also every other file of its
 * list (#2577) -- and is all or nothing: a SAVE that fails leaves
 * every member as it was, and a process stopped at any instant leaves a directory the next
 * savedata operation puts back to either the whole previous save or the whole new one, never
 * a mix. The rule throughout: nothing is deleted or overwritten unless its content proves it
 * is a superseded copy.
 *
 * Names, all reserved (savedata_is_reserved_name) and hidden from every listing:
 *   S_i  .nakagawa-stage-<i>      the staged new bytes of slot i
 *   P(m) .nakagawa-prev-<m>       the previous version of member m while the SAVE runs
 *   J    .nakagawa-journal        the transaction record before the commit
 *   C    .nakagawa-commit         the same record after it: the commit point
 *   K    .nakagawa-kept-<n>-<m>   a file kept out of the way (below); never restored or deleted
 *   R    .nakagawa-kept-replaced-<m>, then .nakagawa-kept-replaced.<n>-<m> from n = 2 on: the
 *                                 versions of member m that saves nobody saw replaced (below)
 * The record lists each slot's member name (as it is spelled on disk), whether a previous
 * version existed (only "no such file" counts as absent; any other error fails the SAVE
 * first), and the size and FNV-1a 64 of the previous and the new content, with a hash over
 * the whole record.
 *
 * SAVE, under the root lock (savedata_lock):
 *   1. recover the directory, which must end with no record, P or S left under a live name;
 *   2. stage each member in S_i (exclusive create, write, guest-clock time, flush);
 *   3. read each existing member for the record;
 *   4. write J (exclusive), flush it and the directory;
 *   5. per slot, rename m -> P(m) if it existed, then S_i -> m, both refusing to replace;
 *   6. flush the directory, then rename J -> C, the commit, and flush again;
 *   7. clean up through recovery: P copies and C go.
 * Any failure closes what is open without deleting anything and runs recovery, whose verdict
 * decides the result: a C it finds means the SAVE committed.
 *
 * Recovery (savedata_recover) reads the disk, never memory:
 *   - J valid: roll back. A slot that had a previous version gets it back from P when the
 *     member holds the new bytes or is missing; one that had none loses the member only if it
 *     holds exactly the new bytes. A member with any other content is not ours and stays.
 *   - C valid: roll forward, never back. Only a lost rename is completed (S still holds the
 *     new bytes); a slot that cannot reach the new bytes is left exactly as found and logged.
 *     P is deleted only where the member holds the new bytes.
 *   - No record but a P: the record was lost (a file system without ordered metadata, or a
 *     file removed from outside), so the directory fails closed and every file is kept.
 *   - A file that may not be deleted but must leave its live name (a duplicate the host refuses
 *     to delete, a stage with foreign content) is renamed to a K name and logged with its path.
 *   - The previous version a save replaced unseen (an automatic list overwrite, or a person's
 *     choice of a row that did not show it), proven by its content, is renamed to an R name of
 *     its own: one number for all members of one save, one above the highest there. THE FIRST
 *     AND THE NEWEST THREE STAY (#6008): the lowest number, the oldest save nobody was shown,
 *     is never replaced or deleted, and neither are the last SAVEDATA_REPLACED_NEWEST numbers. A
 *     copy between them is deleted once a newer save is kept, and the person is told
 *     (sd_trim_replaced). Without a limit every overwrite added a whole copy of the save until
 *     the names ran out and every later SAVE to that slot failed.
 *   - Every slot is classified before any is changed; every step is a no-op when its target
 *     state already holds, so recovery can be repeated.
 *
 * Crash safety needs atomic renames and flushable, ordered metadata (NTFS, ReFS, ext4, xfs,
 * btrfs). FAT32/exFAT, network shares and 9p/drvfs do not order metadata: in-process failures
 * are still all or nothing there, and the content checks keep recovery from destroying data,
 * but a power loss can leave a directory that recovery refuses (every file kept) instead of
 * one it repairs. The run names such a directory to the player ("a refused save directory").
 *
 * The Win32 renames go through the file's own verified handle (SetFileInformationByHandle),
 * never a path-based MoveFileExW, which would resolve the names again. MOVEFILE_WRITE_THROUGH
 * only changes a move Windows performs as copy and delete, which a same-directory rename never
 * is; durability comes from the explicit flushes of each file and of the directory. */
#define SAVEDATA_STAGE_PREFIX SAVEDATA_RESERVED_PREFIX "stage-"
#define SAVEDATA_PREV_PREFIX  SAVEDATA_RESERVED_PREFIX "prev-"
#define SAVEDATA_KEPT_PREFIX  SAVEDATA_RESERVED_PREFIX "kept-"
#define SAVEDATA_REPLACED_PREFIX SAVEDATA_KEPT_PREFIX "replaced" /* then "-<m>" or ".<n>-<m>" */
#define SAVEDATA_JOURNAL_NAME SAVEDATA_RESERVED_PREFIX "journal"
#define SAVEDATA_COMMIT_NAME  SAVEDATA_RESERVED_PREFIX "commit"
#define SAVEDATA_LOCK_NAME    SAVEDATA_RESERVED_PREFIX "savedata-lock"
#define SAVEDATA_SECURE_MAX 99u    /* entries of PARAM.SFO's SAVEDATA_FILE_LIST */
/* The data file, PARAM.SFO, ICON0, ICON1, PIC1 and SND0; over an encrypted save every other file of
 * its list too, which is then at most SAVEDATA_SECURE_MAX with the data file. */
#define SAVEDATA_STAGE_MAX (SAVEDATA_SECURE_MAX + 5u)
#define SAVEDATA_KEPT_MAX 1000u
#define SAVEDATA_REPLACED_NEWEST 3u          /* the newest R numbers that stay, beside the lowest */
#define SAVEDATA_REPLACED_NUMBER_MAX 999999u /* past it a copy goes to a K name */
#define SAVEDATA_REPLACED_WHY "the version a save replaced that nobody was shown" /* in the log */

/* Test builds only: a fault seam over every host operation that changes a save directory
 * (#1387). Each such operation counts one step; ONCE fails step k without doing it, FROM fails
 * k and every later step (a process that stopped, or a disk that stopped taking writes), and
 * EFFECT does step k and then reports failure (a rename that happened but returned an error). */
#ifdef SR_HLE_THREAD_SELFTEST
enum { SD_FAULT_OFF = 0, SD_FAULT_ONCE = 1, SD_FAULT_FROM = 2, SD_FAULT_EFFECT = 3 };
static int s_sd_fault_mode, s_sd_fault_at, s_sd_fault_ops;
void sr_savedata_test_fault(int mode, int at) {
    s_sd_fault_mode = mode;
    s_sd_fault_at = at;
    s_sd_fault_ops = 0;
}
int sr_savedata_test_fault_ops(void) { return s_sd_fault_ops; }
/* 0: go ahead; 1: fail without doing it; 2: do it, then fail. */
static int sd_fault(void) {
    if (s_sd_fault_mode == SD_FAULT_OFF) return 0;
    const int k = ++s_sd_fault_ops;
    if (s_sd_fault_mode == SD_FAULT_ONCE) return k == s_sd_fault_at;
    if (s_sd_fault_mode == SD_FAULT_FROM) return k >= s_sd_fault_at;
    return k == s_sd_fault_at ? 2 : 0;
}
#else
#define sd_fault() 0
#endif

static uint64_t sd_fnv1a64(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
#define SD_FNV_OFFSET 0xcbf29ce484222325ull

/* A file's content, as recovery compares it: absent, or a regular file of `size` bytes whose
 * FNV-1a 64 is `hash`. disk_name is its name as the directory spells it (Win32 names are
 * case-insensitive, so "data.bin" answers to "DATA.BIN"). */
typedef struct {
    int present;
    uint64_t size, hash;
    char disk_name[16];
} SdContent;

static int sd_is(const SdContent *c, uint64_t size, uint64_t hash) {
    return c->present && c->size == size && c->hash == hash;
}

/* One save directory, bound once for a whole operation. */
typedef struct SavedataDir {
    char dir[PATH_MAX];
    int open;
#ifdef _WIN32
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    wchar_t final_dir[SR_VFS_WIDE_CAP];     /* the directory's own verified final path */
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    sr_cd_root root;
    char rel[SR_CD_REL_MAX];
#endif
} SavedataDir;

#ifdef _WIN32
#ifndef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
#define FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000010
#endif
/* Open `name` in the directory (NULL: the directory itself) and verify the object is inside the
 * Memory Stick root. *err receives the Win32 error of a failed open, so "no such file" can be
 * told apart from every other failure. */
static int sd_win_open(const SavedataDir *d, const char *name, DWORD access, DWORD flags,
                       DWORD disposition, DWORD share, HANDLE *out, DWORD *err) {
    char path[PATH_MAX];
    *out = NULL;
    if (err) *err = ERROR_INVALID_NAME;
    if (name ? !path_join(path, sizeof(path), d->dir, name)
             : snprintf(path, sizeof(path), "%s", d->dir) >= (int)sizeof(path))
        return 0;
    wchar_t *wpath = sr_vfs_utf8_to_wide_slashes(path, NULL);
    if (!wpath) return 0;
    /* A create or truncate acts before the handle exists: check where it lands first, never
     * follow a link at the leaf, and never write through a hard link (vfs_path.h has the rule). */
    DWORD open_err;
    HANDLE h = sr_vfs_open_verified_wide(wpath, access, share, flags, disposition,
                                         d->canonical_root, &open_err);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = open_err;
        return 0;
    }
    *out = h;
    return 1;
}

static int sd_win_not_found(DWORD err) {
    return err == ERROR_FILE_NOT_FOUND;
}

/* The final path of an open handle, and the position of its last separator. */
static int sd_win_final(HANDLE h, wchar_t *out, size_t cap, size_t *slash) {
    DWORD len = GetFinalPathNameByHandleW(h, out, (DWORD)cap, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (len == 0 || len >= cap) return 0;
    wchar_t *s = wcsrchr(out, L'\\');
    if (!s) return 0;
    *slash = (size_t)(s - out);
    return 1;
}
#endif

static void sd_dir_close(SavedataDir *d) {
#if !defined(_WIN32) && (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    if (d->open) sr_cd_root_close(&d->root);
#endif
    d->open = 0;
}

static int sd_dir_open(SavedataDir *d, const char *dir) {
    memset(d, 0, sizeof(*d));
    if (snprintf(d->dir, sizeof(d->dir), "%s", dir) >= (int)sizeof(d->dir)) return 0;
#ifdef _WIN32
    if (!ms_canonical_root(d->canonical_root, sizeof(d->canonical_root) / sizeof(wchar_t)))
        return 0;
    HANDLE h;
    size_t slash = 0;
    if (!sd_win_open(d, NULL, FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS, OPEN_EXISTING,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &h, NULL))
        return 0;
    int ok = sd_win_final(h, d->final_dir, sizeof(d->final_dir) / sizeof(wchar_t), &slash);
    CloseHandle(h);
    if (!ok) return 0;
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    if (!savedata_root_relative(dir, d->rel, sizeof(d->rel))) return 0;
    if (sr_cd_root_open(ms_root(), &d->root) != SR_CD_OK) return 0;
#else
    return 0;   /* an unsupported host has no contained write route */
#endif
    d->open = 1;
    return 1;
}

/* Read `name` whole and fill *c. Returns 1 when the answer is known (present or absent), 0 when
 * it is not: an I/O error, or something other than a regular file (a directory or a link) at
 * that name. */
static int sd_content(SavedataDir *d, const char *name, SdContent *c) {
    memset(c, 0, sizeof(*c));
    if (!path_sanitize(name)) return 0;
    uint8_t buf[16384];
    uint64_t h = SD_FNV_OFFSET, total = 0;
#ifdef _WIN32
    HANDLE fh;
    DWORD err = 0;
    if (!sd_win_open(d, name, GENERIC_READ | FILE_READ_ATTRIBUTES,
                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, OPEN_EXISTING,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &fh, &err))
        return sd_win_not_found(err);
    BY_HANDLE_FILE_INFORMATION info;
    int ok = GetFileInformationByHandle(fh, &info) &&
             !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    while (ok) {
        DWORD n = 0;
        if (!ReadFile(fh, buf, (DWORD)sizeof(buf), &n, NULL)) { ok = 0; break; }
        if (!n) break;
        h = sd_fnv1a64(h, buf, n);
        total += n;
    }
    wchar_t final_path[SR_VFS_WIDE_CAP];
    size_t slash = 0;
    snprintf(c->disk_name, sizeof(c->disk_name), "%s", name);
    if (ok && sd_win_final(fh, final_path, sizeof(final_path) / sizeof(wchar_t), &slash)) {
        char leaf[64];
        int n = WideCharToMultiByte(CP_UTF8, 0, final_path + slash + 1, -1, leaf, (int)sizeof(leaf),
                                    NULL, NULL);
        if (n > 1 && (size_t)n <= sizeof(c->disk_name) && sd_stricmp(leaf, name) == 0)
            memcpy(c->disk_name, leaf, (size_t)n);
    }
    CloseHandle(fh);
    if (!ok) return 0;
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    FILE *f = NULL;
    sr_cd_status st = sr_cd_open_file(&d->root, d->rel, name, SR_CD_FILE_READ, &f);
    if (st == SR_CD_NOT_FOUND) return 1;
    if (st != SR_CD_OK || !f) return 0;
    struct stat info;
    int ok = fstat(fileno(f), &info) == 0 && S_ISREG(info.st_mode);
    while (ok) {
        size_t n = fread(buf, 1, sizeof(buf), f);
        h = sd_fnv1a64(h, buf, n);
        total += n;
        if (n < sizeof(buf)) { ok = !ferror(f); break; }
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) return 0;
    snprintf(c->disk_name, sizeof(c->disk_name), "%s", name);
#else
    (void)d; (void)buf; (void)h; (void)total;
    return 0;
#endif
    c->present = 1;
    c->size = total;
    c->hash = h;
    return 1;
}

/* Create `name` exclusively, write `n` bytes, give it the guest-clock time `mtime` (best effort:
 * a time the host refuses is logged, never a failure) and flush it. *nospace reports a full
 * volume. One fault step. */
static int sd_write_new(SavedataDir *d, const char *name, const uint8_t *data, uint32_t n,
                        int64_t mtime, int *nospace) {
    sr_savestate_user_write("savedata-write");
    const int fault = sd_fault();
    if (fault == 1) return 0;
    if ((n > 0 && !data) || !path_sanitize(name)) return 0;
    /* The new file must fit the card (#3745), as a full host volume would refuse it: nothing is
     * created. */
    uint64_t need = 0, avail = 0;
    const int fits = io_memstick_card_admits(0u, n, &need, &avail);
    if (fits < 0) return 0;
    if (fits == 0) {
        fprintf(stderr, "savedata: MEMSTICK_FULL: %s needs %llu 32 KiB clusters; the card has "
                        "%llu free\n", name, (unsigned long long)need, (unsigned long long)avail);
        if (nospace) *nospace = 1;
        return 0;
    }
    int ok, time_ok;
#ifdef _WIN32
    HANDLE h;
    DWORD err = 0;
    if (!sd_win_open(d, name, GENERIC_READ | GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL, CREATE_NEW,
                     FILE_SHARE_READ | FILE_SHARE_DELETE, &h, &err))
        return 0;
    DWORD written = 0;
    ok = !n || (WriteFile(h, data, (DWORD)n, &written, NULL) && written == (DWORD)n);
    if (!ok && nospace) {
        DWORD e = GetLastError();
        *nospace = e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL;
    }
    ULARGE_INTEGER t;
    t.QuadPart = (uint64_t)(mtime + 11644473600) * 10000000ull;
    FILETIME ft = { t.LowPart, t.HighPart };
    time_ok = SetFileTime(h, NULL, &ft, &ft) != 0;
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    FILE *f = NULL;
    if (sr_cd_open_file(&d->root, d->rel, name, SR_CD_FILE_READ_WRITE_NEW, &f) != SR_CD_OK || !f)
        return 0;
#ifdef SR_CD_BACKEND_3DS
    /* One archive write for each staged member or journal, then one file flush. */
    errno = 0;
    ssize_t wrote = -1;
    if (n && n <= INT32_MAX) wrote = write(fileno(f), data, n);
    ok = !n || wrote == (ssize_t)n;
    /* A short count sets no errno: the card took what it had room for. */
    if (!ok && nospace) *nospace = wrote >= 0 || errno == ENOSPC;
    (void)mtime;
    time_ok = 0; /* SD devoptab exposes no timestamp setter. */
#else
    ok = !n || fwrite(data, 1, n, f) == n;
    if (ok && fflush(f) != 0) ok = 0;
    if (!ok && nospace) *nospace = errno == ENOSPC;
    struct timespec times[2] = { { (time_t)mtime, 0 }, { (time_t)mtime, 0 } };
    time_ok = futimens(fileno(f), times) == 0;
#endif
    if (ok && fsync(fileno(f)) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
#else
    (void)d; (void)data; (void)n; (void)mtime; (void)nospace; (void)time_ok;
    return 0;
#endif
    if (!time_ok)
        fprintf(stderr, "savedata: %s/%s keeps the host's time: the guest-clock time was refused\n",
                d->dir, name);
    return ok && fault != 2;
}

/* Rename `from` to `to` in the directory. replace == 0 refuses an existing destination. Win32:
 * through the source's own handle, pinned to the object at that name (a link or directory there
 * is refused) and checked to be in this very directory; POSIX: sr_cd_rename_file_ex. One fault
 * step. */
static int sd_rename(SavedataDir *d, const char *from, const char *to, int replace) {
    sr_savestate_user_write("savedata-rename");
    io_memstick_changed();
    const int fault = sd_fault();
    if (fault == 1) return 0;
    if (!path_sanitize(from) || !path_sanitize(to)) return 0;
    int ok = 0;
#ifdef _WIN32
    HANDLE h;
    if (!sd_win_open(d, from, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, OPEN_EXISTING,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &h, NULL))
        return 0;
    BY_HANDLE_FILE_INFORMATION info;
    wchar_t final_path[SR_VFS_WIDE_CAP];
    size_t slash = 0;
    if (GetFileInformationByHandle(h, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        sd_win_final(h, final_path, sizeof(final_path) / sizeof(wchar_t), &slash) &&
        wcslen(d->final_dir) == slash && _wcsnicmp(final_path, d->final_dir, slash) == 0) {
        const size_t cap = sizeof(final_path) / sizeof(final_path[0]);
        int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, to, -1, NULL, 0);
        if (need > 1 && slash + 1u + (size_t)need <= cap) {
            size_t name_chars = slash + 1u + (size_t)(need - 1);
            size_t total = offsetof(FILE_RENAME_INFO, FileName) + (name_chars + 1u) * sizeof(wchar_t);
            FILE_RENAME_INFO *ri = (FILE_RENAME_INFO *)malloc(total);
            if (ri) {
                memset(ri, 0, total);
                ri->FileNameLength = (DWORD)(name_chars * sizeof(wchar_t));
                memcpy(ri->FileName, final_path, (slash + 1u) * sizeof(wchar_t));
                MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, to, -1,
                                    ri->FileName + slash + 1u, need);
#if defined(FILE_RENAME_FLAG_POSIX_SEMANTICS) && defined(NTDDI_VERSION) && \
    NTDDI_VERSION >= 0x0A000002
                /* POSIX semantics let the rename go ahead while a guest sceIoOpen descriptor
                 * (which shares delete access) holds the file open, as renameat does. Hosts
                 * without the class or the flag get the classic rename. */
                ri->Flags = FILE_RENAME_FLAG_POSIX_SEMANTICS |
                            (replace ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS : 0u);
                ok = SetFileInformationByHandle(h, FileRenameInfoEx, ri, (DWORD)total);
                if (!ok) {
                    DWORD err = GetLastError();
                    if (err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED ||
                        err == ERROR_CALL_NOT_IMPLEMENTED || err == ERROR_INVALID_FUNCTION) {
                        ri->Flags = 0;
                        ri->ReplaceIfExists = replace ? TRUE : FALSE;
                        ok = SetFileInformationByHandle(h, FileRenameInfo, ri, (DWORD)total);
                    }
                }
#else
                ri->ReplaceIfExists = replace ? TRUE : FALSE;
                ok = SetFileInformationByHandle(h, FileRenameInfo, ri, (DWORD)total);
#endif
                free(ri);
            }
        }
    }
    CloseHandle(h);
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char a[SR_CD_REL_MAX], b[SR_CD_REL_MAX];
    ok = snprintf(a, sizeof(a), "%s/%s", d->rel, from) < (int)sizeof(a) &&
         snprintf(b, sizeof(b), "%s/%s", d->rel, to) < (int)sizeof(b) &&
         sr_cd_rename_file_ex(&d->root, a, b, replace) == SR_CD_OK;
#else
    (void)d; (void)replace;
#endif
    return ok && fault != 2;
}

/* Delete one file (never a directory). 1 when it is gone, or was never there. A read-only file
 * is deleted too where the host allows it (FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE): a
 * member a game made read-only must not leave its previous version stuck. One fault step. */
static int sd_delete(SavedataDir *d, const char *name) {
    sr_savestate_user_write("savedata-delete");
    io_memstick_changed();
    const int fault = sd_fault();
    if (fault == 1) return 0;
    if (!path_sanitize(name)) return 0;
    int ok = 0;
#ifdef _WIN32
    HANDLE h;
    DWORD err = 0;
    if (!sd_win_open(d, name, DELETE | FILE_READ_ATTRIBUTES,
                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, OPEN_EXISTING,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &h, &err))
        return sd_win_not_found(err) && fault != 2;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
#if defined(FILE_DISPOSITION_FLAG_POSIX_SEMANTICS)  /* the Ex class (Windows 10 1709+) */
        FILE_DISPOSITION_INFO_EX ex;
        ex.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                   FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
        ok = SetFileInformationByHandle(h, FileDispositionInfoEx, &ex, sizeof(ex));
        if (!ok) {
            ex.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
            ok = SetFileInformationByHandle(h, FileDispositionInfoEx, &ex, sizeof(ex));
        }
#endif
        if (!ok) ok = sr_vfs_dispose_by_handle(h);
    }
    CloseHandle(h);
#elif (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    sr_cd_status st = sr_cd_delete_leaf(&d->root, d->rel, name);
    ok = st == SR_CD_OK || st == SR_CD_NOT_FOUND;
#else
    (void)d;
#endif
    return ok && fault != 2;
}

/* Checkpoint publication after a round of renames. Desktop requests a directory
 * flush. SDMC can check the namespace but offers no directory durability barrier. */
static int sd_metadata_checkpoint(SavedataDir *d) {
    const int fault = sd_fault();
    if (fault == 1) return 0;
    int ok = 0;
#ifdef _WIN32
    HANDLE h;
    /* FlushFileBuffers needs write access to the directory handle; FILE_ADD_FILE is enough
     * (on NTFS a read-only handle is refused with ERROR_ACCESS_DENIED). */
    if (sd_win_open(d, NULL, FILE_ADD_FILE | FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS,
                    OPEN_EXISTING, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &h, NULL)) {
        ok = FlushFileBuffers(h) != 0;
        CloseHandle(h);
    }
#elif defined(SR_CD_BACKEND_3DS) && !defined(SR_CD_FAT)
    static int reported;
    if (!reported) {
        reported = 1;
        fputs("SAVEDATA_SD_METADATA_NOT_DURABLE: FAT metadata has no directory flush\n", stderr);
    }
    ok = sr_cd_dir_is_contained(&d->root, d->rel) == SR_CD_OK;
#elif defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_FAT)
    ok = sr_cd_sync_dir(&d->root, d->rel) == SR_CD_OK;
#else
    (void)d;
#endif
    return ok && fault != 2;
}

static int stage_name(char *out, size_t cap, unsigned index) {
    int n = snprintf(out, cap, SAVEDATA_STAGE_PREFIX "%u", index);
    return n > 0 && (size_t)n < cap && path_sanitize(out);
}

static int prev_name(char *out, size_t cap, const char *member) {
    int n = snprintf(out, cap, SAVEDATA_PREV_PREFIX "%s", member);
    return n > 0 && (size_t)n < cap && path_sanitize(out);
}

/* Move `name` to the first free K name for `member`, keeping it. */
static int sd_keep(SavedataDir *d, const char *name, const char *member, const char *why) {
    char kept[64];
    for (unsigned seq = 0; seq < SAVEDATA_KEPT_MAX; seq++) {
        SdContent c;
        int n = snprintf(kept, sizeof(kept), SAVEDATA_KEPT_PREFIX "%u-%s", seq, member);
        if (n <= 0 || (size_t)n >= sizeof(kept) || !path_sanitize(kept)) return 0;
        if (!sd_content(d, kept, &c)) return 0;
        if (c.present) continue;
        if (!sd_rename(d, name, kept, 0)) break;
        fprintf(stderr, "savedata: kept %s/%s as %s (%s)\n", d->dir, name, kept, why);
        return 1;
    }
    fprintf(stderr, "savedata: could not keep %s/%s out of the way (%s)\n", d->dir, name, why);
    return 0;
}

/* The R name of `member` with this number (see "the SAVE transaction"). */
static int replaced_name(char *out, size_t cap, unsigned number, const char *member) {
    int n = number == 1u ? snprintf(out, cap, SAVEDATA_REPLACED_PREFIX "-%s", member)
                         : snprintf(out, cap, SAVEDATA_REPLACED_PREFIX ".%u-%s", number, member);
    return number != 0u && n > 0 && (size_t)n < cap && path_sanitize(out);
}

/* The number of a directory entry's R name, 0 when it is none. */
static unsigned replaced_number(const char *entry) {
    const size_t prefix = sizeof(SAVEDATA_REPLACED_PREFIX) - 1u;
    unsigned number = 0;
    if (strncmp(entry, SAVEDATA_REPLACED_PREFIX, prefix) != 0) return 0;
    entry += prefix;
    if (*entry == '-') return entry[1] ? 1u : 0u;
    if (*entry++ != '.' || *entry == '0') return 0;
    for (; *entry >= '0' && *entry <= '9'; entry++) {
        number = number * 10u + (unsigned)(*entry - '0');
        if (number > SAVEDATA_REPLACED_NUMBER_MAX) return 0;
    }
    return *entry == '-' && entry[1] && number > 1u ? number : 0u;
}

/* The lowest and the highest R number in the directory, both 0 when it has none. 0 when the
 * directory cannot be read in full. */
static int sd_replaced_range(SavedataDir *d, unsigned *lowest, unsigned *highest) {
    SdHostDir dd;
    const char *entry;
    *lowest = *highest = 0;
    if (!sd_host_dir_open(&dd, d->dir)) return 0;
    while ((entry = sd_host_dir_next(&dd)) != NULL) {
        const unsigned number = replaced_number(entry);
        if (!number) continue;
        if (!*lowest || number < *lowest) *lowest = number;
        if (number > *highest) *highest = number;
    }
    const int ok = dd.error == 0;
    sd_host_dir_close(&dd);
    return ok;
}

/* Keep `name`, the proven previous version of `member` that a save replaced unseen, under its R
 * name with this number. It never replaces a file: with no number, or when the name cannot be
 * taken, `name` goes to a K name. */
static int sd_keep_replaced(SavedataDir *d, const char *name, const char *member, unsigned number) {
    char kept[64];
    if (replaced_name(kept, sizeof(kept), number, member) && sd_rename(d, name, kept, 0)) {
        fprintf(stderr, "savedata: kept %s/%s as %s (" SAVEDATA_REPLACED_WHY ")\n", d->dir, name, kept);
        return 1;
    }
    return sd_keep(d, name, member, SAVEDATA_REPLACED_WHY);
}

static void sd_toast_trimmed(const char *dir);   /* below, with the other messages */

/* Delete the R copies between the lowest number and the newest SAVEDATA_REPLACED_NEWEST, and tell
 * the person. A copy the host does not delete stays for the next such save. */
static void sd_trim_replaced(SavedataDir *d) {
    char names[SAVEDATA_STAGE_MAX][64];       /* a whole copy fits, so none is cut in two */
    unsigned lowest, highest, n = 0, deleted = 0;
    SdHostDir dd;
    const char *entry;
    if (!sd_replaced_range(d, &lowest, &highest) || !sd_host_dir_open(&dd, d->dir)) return;
    while (n < sizeof(names) / sizeof(names[0]) && (entry = sd_host_dir_next(&dd)) != NULL) {
        const unsigned number = replaced_number(entry);
        const size_t len = strlen(entry);
        if (number > lowest && number + SAVEDATA_REPLACED_NEWEST <= highest && len < sizeof(names[0]))
            memcpy(names[n++], entry, len + 1u);
    }
    sd_host_dir_close(&dd);
    for (unsigned i = 0; i < n; i++) {
        const int gone = sd_delete(d, names[i]);
        fprintf(stderr, "savedata: %s %s/%s: the first kept copy and the newest %u stay\n",
                gone ? "deleted" : "could not delete", d->dir, names[i], SAVEDATA_REPLACED_NEWEST);
        if (gone) deleted++;
    }
    if (deleted) sd_toast_trimmed(d->dir);
}

/* Delete a proven duplicate; if the host refuses, keep it under a K name instead. */
static int sd_drop(SavedataDir *d, const char *name, const char *member) {
    return sd_delete(d, name) || sd_keep(d, name, member, "the host refused to delete it");
}

/* ---- the transaction record ----------------------------------------------------------------- */
#define SD_RECORD_MAGIC   0x4a534b4eu   /* "NKSJ" */
#define SD_RECORD_VERSION 1u
#define SD_RECORD_FLAG_KEEP_PREVIOUS 1u /* keep the replaced version, which nobody was shown */
#define SD_RECORD_HEAD    16u           /* magic, version, flags, slot count */
#define SD_RECORD_SLOT    56u           /* name[16], prev, pad[7], old size/hash, new size/hash */
#define SD_RECORD_MAX     (SD_RECORD_HEAD + SD_RECORD_SLOT * SAVEDATA_STAGE_MAX + 8u)

typedef struct {
    char name[16];
    uint8_t prev;                       /* a regular file held the member name */
    uint64_t old_size, old_hash, new_size, new_hash;
} SdSlot;

typedef struct {
    uint32_t flags;
    unsigned n;
    SdSlot s[SAVEDATA_STAGE_MAX];
} SdRecord;

static void sd_put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void sd_put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t sd_get32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}
static uint64_t sd_get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static uint32_t sd_record_encode(const SdRecord *r, uint8_t *out) {
    memset(out, 0, SD_RECORD_MAX);
    sd_put32(out + 0, SD_RECORD_MAGIC);
    sd_put32(out + 4, SD_RECORD_VERSION);
    sd_put32(out + 8, r->flags);
    sd_put32(out + 12, r->n);
    for (unsigned i = 0; i < r->n; i++) {
        uint8_t *s = out + SD_RECORD_HEAD + SD_RECORD_SLOT * i;
        memcpy(s, r->s[i].name, sizeof(r->s[i].name));
        s[16] = r->s[i].prev;
        sd_put64(s + 24, r->s[i].old_size);
        sd_put64(s + 32, r->s[i].old_hash);
        sd_put64(s + 40, r->s[i].new_size);
        sd_put64(s + 48, r->s[i].new_hash);
    }
    uint32_t body = SD_RECORD_HEAD + SD_RECORD_SLOT * r->n;
    sd_put64(out + body, sd_fnv1a64(SD_FNV_OFFSET, out, body));
    return body + 8u;
}

enum { SD_REC_ABSENT, SD_REC_VALID, SD_REC_INVALID, SD_REC_ERROR };

/* Read and validate a record: exact length, magic, version, slot count, every name a safe,
 * unreserved component unique under case folding, and the hash. A record whose hash holds but
 * whose version is unknown is INVALID too (it is not ours to interpret). */
static int sd_record_read(SavedataDir *d, const char *name, SdRecord *r) {
    SdContent c;
    uint8_t b[SD_RECORD_MAX];
    uint32_t n = 0;
    memset(r, 0, sizeof(*r));
    if (!sd_content(d, name, &c)) return SD_REC_ERROR;
    if (!c.present) return SD_REC_ABSENT;
    if (c.size > SD_RECORD_MAX) return SD_REC_INVALID;
    if (host_read_exact(d->dir, name, b, (uint32_t)sizeof(b), &n) != 1) return SD_REC_ERROR;
    if (n < SD_RECORD_HEAD + 8u || sd_get32(b) != SD_RECORD_MAGIC) return SD_REC_INVALID;
    r->flags = sd_get32(b + 8);
    r->n = sd_get32(b + 12);
    if (r->n < 1u || r->n > SAVEDATA_STAGE_MAX || n != SD_RECORD_HEAD + SD_RECORD_SLOT * r->n + 8u ||
        sd_get64(b + n - 8u) != sd_fnv1a64(SD_FNV_OFFSET, b, n - 8u) ||
        sd_get32(b + 4) != SD_RECORD_VERSION)
        return SD_REC_INVALID;
    for (unsigned i = 0; i < r->n; i++) {
        const uint8_t *s = b + SD_RECORD_HEAD + SD_RECORD_SLOT * i;
        memcpy(r->s[i].name, s, sizeof(r->s[i].name));
        r->s[i].name[sizeof(r->s[i].name) - 1u] = '\0';
        r->s[i].prev = s[16];
        r->s[i].old_size = sd_get64(s + 24);
        r->s[i].old_hash = sd_get64(s + 32);
        r->s[i].new_size = sd_get64(s + 40);
        r->s[i].new_hash = sd_get64(s + 48);
        if (!path_sanitize(r->s[i].name) || savedata_is_reserved_name(r->s[i].name) ||
            r->s[i].prev > 1u)
            return SD_REC_INVALID;
        for (unsigned j = 0; j < i; j++)
            if (sd_stricmp(r->s[j].name, r->s[i].name) == 0) return SD_REC_INVALID;
    }
    return SD_REC_VALID;
}

/* ---- recovery ------------------------------------------------------------------------------- */
enum { SD_RECOVER_CLEAN, SD_RECOVER_ROLLED_BACK, SD_RECOVER_COMMITTED, SD_RECOVER_FAILED };

/* The live bookkeeping names in the directory: stage and prev temporaries (K names are kept on
 * purpose and do not count). Returns -1 when the directory cannot be read. */
static int sd_scan(SavedataDir *d, char names[][40], int cap, int *has_prev) {
    SdHostDir dd;
    int n = 0;
    *has_prev = 0;
    if (!sd_host_dir_open(&dd, d->dir)) return -1;
    const char *entry;
    while ((entry = sd_host_dir_next(&dd)) != NULL) {
        const int prev = !strncmp(entry, SAVEDATA_PREV_PREFIX, sizeof(SAVEDATA_PREV_PREFIX) - 1u);
        const int stage = !strncmp(entry, SAVEDATA_STAGE_PREFIX, sizeof(SAVEDATA_STAGE_PREFIX) - 1u);
        if (!prev && !stage) continue;
        if (prev) *has_prev = 1;
        const size_t len = strlen(entry);
        if (n < cap && len < 40u) memcpy(names[n++], entry, len + 1u);
        else n = cap + 1;               /* more than the scan holds: the caller fails closed */
    }
    if (dd.error) {
        /* A short scan could miss a stage or prev file, so it is no scan (#3408). */
        fprintf(stderr, "savedata: reading the directory %s failed (errno=%d); its bookkeeping "
                "files cannot be checked\n", d->dir, dd.error);
        n = -1;
    }
    sd_host_dir_close(&dd);
    return n;
}

static void sd_log_slot(const char *what, const SavedataDir *d, const SdSlot *s,
                        const SdContent *m, const SdContent *p, const SdContent *st) {
    fprintf(stderr, "savedata: %s %s/%s: member %s, previous copy %s, staged copy %s\n", what,
            d->dir, s->name,
            !m->present ? "absent" : sd_is(m, s->new_size, s->new_hash) ? "new" :
                sd_is(m, s->old_size, s->old_hash) && s->prev ? "old" : "other",
            !p->present ? "absent" : sd_is(p, s->old_size, s->old_hash) ? "old" : "other",
            !st->present ? "absent" : sd_is(st, s->new_size, s->new_hash) ? "new" : "other");
}

/* Classify every slot of a record: its member, its P and its S. */
static int sd_classify(SavedataDir *d, const SdRecord *r, SdContent m[], SdContent p[],
                       SdContent s[]) {
    for (unsigned i = 0; i < r->n; i++) {
        char pn[40], sn[40];
        if (!prev_name(pn, sizeof(pn), r->s[i].name) || !stage_name(sn, sizeof(sn), i) ||
            !sd_content(d, r->s[i].name, &m[i]) || !sd_content(d, pn, &p[i]) ||
            !sd_content(d, sn, &s[i])) {
            fprintf(stderr, "savedata: recovery of %s cannot read slot %s\n", d->dir, r->s[i].name);
            return 0;
        }
    }
    return 1;
}

/* Roll back an uncommitted SAVE (J valid). Returns 0 when a slot's previous version cannot be
 * proven present (fail closed, nothing changed), 1 when every member is back; *leftover is set
 * when a duplicate could not be removed (the record then stays, so a later recovery retries). */
static int sd_roll_back(SavedataDir *d, const SdRecord *r, int *leftover) {
    SdContent m[SAVEDATA_STAGE_MAX], p[SAVEDATA_STAGE_MAX], s[SAVEDATA_STAGE_MAX];
    if (!sd_classify(d, r, m, p, s)) return 0;
    enum { KEEP, RESTORE, REMOVE } act[SAVEDATA_STAGE_MAX];
    for (unsigned i = 0; i < r->n; i++) {
        const SdSlot *sl = &r->s[i];
        act[i] = KEEP;
        if (sl->prev) {
            if (sd_is(&m[i], sl->old_size, sl->old_hash)) continue;
            if (sd_is(&p[i], sl->old_size, sl->old_hash) &&
                (!m[i].present || sd_is(&m[i], sl->new_size, sl->new_hash))) {
                act[i] = RESTORE;
                continue;
            }
            sd_log_slot("rollback refused for", d, sl, &m[i], &p[i], &s[i]);
            return 0;
        }
        if (sd_is(&m[i], sl->new_size, sl->new_hash)) act[i] = REMOVE;
        else if (m[i].present) sd_log_slot("rollback keeps a file it did not write:", d, sl, &m[i], &p[i], &s[i]);
    }
    for (unsigned i = 0; i < r->n; i++) {
        const SdSlot *sl = &r->s[i];
        char pn[40], sn[40];
        (void)prev_name(pn, sizeof(pn), sl->name);
        (void)stage_name(sn, sizeof(sn), i);
        if (act[i] == RESTORE) {
            if (!sd_rename(d, pn, sl->name, m[i].present)) return 0;
            p[i].present = 0;
        } else if (act[i] == REMOVE) {
            if (!sd_drop(d, sl->name, sl->name)) return 0;
        }
        if (p[i].present &&
            !(sd_is(&p[i], sl->old_size, sl->old_hash) ? sd_drop(d, pn, sl->name)
                                                       : sd_keep(d, pn, sl->name, "an unproven previous copy")))
            *leftover = 1;
        if (s[i].present &&
            !(sd_is(&s[i], sl->new_size, sl->new_hash) ? sd_drop(d, sn, sl->name)
                                                       : sd_keep(d, sn, sl->name, "a staged file it did not write")))
            *leftover = 1;
    }
    return 1;
}

/* The R number for the previous versions this record's save replaced, 0 for none. A recovery that
 * goes on after some of them were kept takes their number, so that one save's members stay together.
 * That is the highest there, and only when a previous version gone from its place is found under it:
 * it may have gone to a K name, and the number may be another save's. */
static unsigned sd_replaced_next(SavedataDir *d, const SdRecord *r, const SdContent p[]) {
    unsigned lowest, highest;
    int resumed = 0;
    if (!sd_replaced_range(d, &lowest, &highest)) return 0;
    for (unsigned i = 0; highest && !resumed && i < r->n; i++) {
        const SdSlot *sl = &r->s[i];
        char kept[64];
        SdContent c;
        if (!sl->prev || p[i].present) continue;
        if (!replaced_name(kept, sizeof(kept), highest, sl->name) || !sd_content(d, kept, &c)) return 0;
        resumed = sd_is(&c, sl->old_size, sl->old_hash);
    }
    return resumed ? highest : highest < SAVEDATA_REPLACED_NUMBER_MAX ? highest + 1u : 0u;
}

/* Finish a committed SAVE (C valid), never undoing it: complete each lost rename, then delete
 * P only where the member holds the new bytes (keep it under an R name when the record asks to
 * keep the previous version). Every slot is checked first: when any slot can reach its new bytes
 * neither in its member nor in its stage (a file system that lost a rename, or a member changed
 * from outside), nothing is touched and the record, every copy and every stage stay where they
 * are, so the save is never left partial with no record to repair it. */
static int sd_roll_forward(SavedataDir *d, const SdRecord *r, int *leftover) {
    SdContent m[SAVEDATA_STAGE_MAX], p[SAVEDATA_STAGE_MAX], s[SAVEDATA_STAGE_MAX];
    const int keep_previous = (r->flags & SD_RECORD_FLAG_KEEP_PREVIOUS) != 0;
    if (!sd_classify(d, r, m, p, s)) return 0;
    for (unsigned i = 0; i < r->n; i++) {
        const SdSlot *sl = &r->s[i];
        if (sd_is(&m[i], sl->new_size, sl->new_hash) || sd_is(&s[i], sl->new_size, sl->new_hash))
            continue;
        sd_log_slot("committed save cannot reach the new version of", d, sl, &m[i], &p[i], &s[i]);
        fprintf(stderr, "savedata: %s fails closed: its commit record and every copy are kept\n",
                d->dir);
        return 0;
    }
    const unsigned number = keep_previous ? sd_replaced_next(d, r, p) : 0u;
    for (unsigned i = 0; i < r->n; i++) {
        const SdSlot *sl = &r->s[i];
        char pn[40], sn[40];
        (void)prev_name(pn, sizeof(pn), sl->name);
        (void)stage_name(sn, sizeof(sn), i);
        int done = sd_is(&m[i], sl->new_size, sl->new_hash);
        if (!done && sd_is(&s[i], sl->new_size, sl->new_hash)) {
            /* A rename the crash lost: move whatever holds the member name aside, then publish. */
            if (m[i].present) {
                if (!p[i].present) {
                    if (!sd_rename(d, sl->name, pn, 0)) return 0;
                    p[i] = m[i];
                } else if (!sd_keep(d, sl->name, sl->name, "the file a committed save replaces")) {
                    return 0;
                }
            }
            if (!sd_rename(d, sn, sl->name, 0)) return 0;
            s[i].present = 0;
            done = 1;
        }
        if (p[i].present) {
            const int superseded = done && sd_is(&p[i], sl->old_size, sl->old_hash);
            int ok = superseded && !keep_previous ? sd_drop(d, pn, sl->name)
                   : superseded ? sd_keep_replaced(d, pn, sl->name, number)
                   : sd_keep(d, pn, sl->name, keep_previous ? SAVEDATA_REPLACED_WHY
                                                            : "a previous copy it cannot prove superseded");
            if (!ok) *leftover = 1;
        }
        if (s[i].present &&
            !(sd_is(&s[i], sl->new_size, sl->new_hash) ? sd_drop(d, sn, sl->name)
                                                       : sd_keep(d, sn, sl->name, "a staged file it did not write")))
            *leftover = 1;
    }
    if (keep_previous && !*leftover) sd_trim_replaced(d);
    return 1;
}

/* Put one save directory back to a whole save (see "the SAVE transaction"). require_empty: the
 * caller is about to SAVE, so no record, P or S may remain under a live name. *unfinished: 1
 * when a usable directory still holds bookkeeping this recovery could not finish (leftover),
 * which a later recovery retries and a SAVE refuses. */
static int sd_recover_verdict(SavedataDir *d, int require_empty, int *unfinished) {
    SdRecord jr, cr;
    int leftover = 0, result = SD_RECOVER_CLEAN;
    *unfinished = 0;
    const int jst = sd_record_read(d, SAVEDATA_JOURNAL_NAME, &jr);
    const int cst = sd_record_read(d, SAVEDATA_COMMIT_NAME, &cr);
    if (jst == SD_REC_ERROR || cst == SD_REC_ERROR) {
        fprintf(stderr, "savedata: recovery of %s cannot read its transaction record\n", d->dir);
        return SD_RECOVER_FAILED;
    }
    if (cst == SD_REC_INVALID) {
        fprintf(stderr, "savedata: %s has a damaged commit record; every file is kept\n", d->dir);
        return SD_RECOVER_FAILED;
    }
    if (jst == SD_REC_VALID) {
        if (!sd_roll_back(d, &jr, &leftover)) return SD_RECOVER_FAILED;
        if (!leftover && !sd_metadata_checkpoint(d)) leftover = 1;
        if (!leftover && !sd_drop(d, SAVEDATA_JOURNAL_NAME, "journal")) leftover = 1;
        result = SD_RECOVER_ROLLED_BACK;
        fprintf(stderr, "savedata: %s: an unfinished save was rolled back; the previous save stands\n",
                d->dir);
    } else if (jst == SD_REC_INVALID) {
        /* Renames start only after J is whole on disk, so a damaged J with no P means nothing
         * was moved: its stage files are uncommitted bytes. With a P, fail closed. */
        char names[SAVEDATA_STAGE_MAX][40];
        int has_prev = 0, n = sd_scan(d, names, (int)SAVEDATA_STAGE_MAX, &has_prev);
        if (n < 0 || n > (int)SAVEDATA_STAGE_MAX || has_prev) {
            fprintf(stderr, "savedata: %s has a damaged journal beside a previous copy; every file "
                    "is kept\n", d->dir);
            return SD_RECOVER_FAILED;
        }
        for (int i = 0; i < n; i++) if (!sd_delete(d, names[i])) leftover = 1;
        if (!sd_drop(d, SAVEDATA_JOURNAL_NAME, "journal")) leftover = 1;
    }
    if (cst == SD_REC_VALID) {
        if (!sd_roll_forward(d, &cr, &leftover)) return SD_RECOVER_FAILED;
        if (!leftover && !sd_metadata_checkpoint(d)) leftover = 1;
        if (!leftover && !sd_drop(d, SAVEDATA_COMMIT_NAME, "commit")) leftover = 1;
        if (!leftover) (void)sd_metadata_checkpoint(d);
        result = SD_RECOVER_COMMITTED;
    }
    if (jst == SD_REC_ABSENT && cst == SD_REC_ABSENT) {
        char names[SAVEDATA_STAGE_MAX][40];
        int has_prev = 0, n = sd_scan(d, names, (int)SAVEDATA_STAGE_MAX, &has_prev);
        if (n < 0 || n > (int)SAVEDATA_STAGE_MAX) return SD_RECOVER_FAILED;
        for (int i = 0; i < n; i++) {
            if (strncmp(names[i], SAVEDATA_PREV_PREFIX, sizeof(SAVEDATA_PREV_PREFIX) - 1u) != 0)
                continue;
            /* A P with no record: only a lost record leaves one. A P that equals its member is
             * a duplicate and is kept aside; any other P means a save may be split, so every
             * file stays where it is. */
            const char *member = names[i] + sizeof(SAVEDATA_PREV_PREFIX) - 1u;
            SdContent pc, mc;
            if (!path_sanitize(member) || savedata_is_reserved_name(member) ||
                !sd_content(d, names[i], &pc) || !sd_content(d, member, &mc) || !mc.present ||
                mc.size != pc.size || mc.hash != pc.hash) {
                fprintf(stderr, "savedata: %s holds %s with no transaction record; every file is "
                        "kept\n", d->dir, names[i]);
                return SD_RECOVER_FAILED;
            }
            if (!sd_keep(d, names[i], member, "a duplicate left with no record")) leftover = 1;
        }
        for (int i = 0; i < n; i++)    /* stage files with no record were never committed */
            if (!strncmp(names[i], SAVEDATA_STAGE_PREFIX, sizeof(SAVEDATA_STAGE_PREFIX) - 1u) &&
                !sd_delete(d, names[i]))
                leftover = 1;
    }
    if (require_empty) {
        SdContent j, c;
        char names[16][40];
        int has_prev = 0, n = sd_scan(d, names, 16, &has_prev);
        if (n != 0 || !sd_content(d, SAVEDATA_JOURNAL_NAME, &j) || j.present ||
            !sd_content(d, SAVEDATA_COMMIT_NAME, &c) || c.present) {
            fprintf(stderr, "savedata: %s still holds bookkeeping files a SAVE would collide "
                    "with; the SAVE is refused and every file is kept\n", d->dir);
            return SD_RECOVER_FAILED;
        }
    }
    *unfinished = require_empty ? 0 : leftover;   /* require_empty found nothing left */
    return result;
}

/* ---- a refused save directory, for the player (#4584) -------------------------------------
 * A directory recovery refuses keeps every file, and every later SAVE, LOAD, DELETE and SIZES of
 * it fails with an access error until it is repaired, so the game can only report a broken save.
 * The run names it in its boot events (nk_savedata_event_format), by the save's own folder name
 * and never by its host path, so the player can say after the run which save it is, that its
 * files were kept and what to do. One line when a directory is first refused in the run, one
 * when a later recovery finishes it; the stderr lines above keep the details. A recovery for a
 * LOAD tolerates bookkeeping it could not finish (its leftover), which a SAVE refuses
 * (require_empty), so a LOAD that works with a leftover is no proof that saving works again.
 * This adds no host operation, so the fault and directory-read seams count the same steps.
 *
 * The table of refused directories grows with the run, so every one of them can be named as
 * recovered. Each line carries how many are refused after it, which the player keeps to say how
 * many remain past the names it shows. Only when no memory is left to hold a name is a directory
 * counted without one (s_sd_refused_lost): it is named at each refusal and counted each time,
 * never named as recovered, so the count can only stay too high, never fall short. */
static char (*s_sd_refused)[NK_SAVEDATA_EVENT_NAME_MAX];
static size_t s_sd_refused_count, s_sd_refused_cap;
static unsigned long s_sd_refused_lost;

static void sd_boot_event(const char *format, ...) {
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, 0u, format, args);
    va_end(args);
}

/* save_dir's last component: the save's folder, <gameName><saveName>. */
static const char *sd_leaf(const char *dir) {
    const char *leaf = dir;
    for (const char *p = dir; *p; p++)
        if (*p == '/' || *p == '\\') leaf = p + 1;
    return leaf;
}

/* ---- a refused save, said in the game (#4850, #4948) ----------------------------------------
 * The game only gets an error, which it may show as a broken save. So the person is also told,
 * in a short toast (gui_toast), by the save's folder name as the boot event names it: when
 * recovery first refuses a folder (sd_note_verdict), and the first time in the run a folder is
 * refused for its encryption (savedata_encrypted, "an encrypted save"), once for each `format`, the
 * sentence that names the folder. The stderr lines keep the details. */
#define SD_TOAST_HEAD NK_UI_STR(RUNTIME_TOAST_SAVE_REFUSED)
typedef struct {
    char leaf[NK_SAVEDATA_EVENT_NAME_MAX];
    const char *format;
} SdToasted;
static SdToasted *s_sd_toasted_encrypted;
static size_t s_sd_toasted_encrypted_count, s_sd_toasted_encrypted_cap;

static void sd_toast_encrypted(const char *dir, const char *format) {
    const char *leaf = sd_leaf(dir);
    const size_t leaf_len = strlen(leaf);
    if (leaf_len >= NK_SAVEDATA_EVENT_NAME_MAX) return;   /* no save a game can ask for */
    for (size_t i = 0; i < s_sd_toasted_encrypted_count; i++)
        if (strcmp(s_sd_toasted_encrypted[i].leaf, leaf) == 0 &&
            strcmp(s_sd_toasted_encrypted[i].format, format) == 0) return;
    if (s_sd_toasted_encrypted_count == s_sd_toasted_encrypted_cap) {
        const size_t cap = s_sd_toasted_encrypted_cap ? s_sd_toasted_encrypted_cap * 2u : 8u;
        void *grown = cap > SIZE_MAX / sizeof(*s_sd_toasted_encrypted)
            ? NULL : realloc(s_sd_toasted_encrypted, cap * sizeof(*s_sd_toasted_encrypted));
        if (grown) {
            s_sd_toasted_encrypted = (SdToasted *)grown;
            s_sd_toasted_encrypted_cap = cap;
        }
    }
    /* With no memory left to remember it, the folder is said again at its next refusal. */
    if (s_sd_toasted_encrypted_count < s_sd_toasted_encrypted_cap) {
        SdToasted *said = &s_sd_toasted_encrypted[s_sd_toasted_encrypted_count++];
        memcpy(said->leaf, leaf, leaf_len + 1u);
        said->format = format;
    }
    char text[NK_SAVEDATA_EVENT_NAME_MAX + 160u];
    snprintf(text, sizeof text, format, leaf);
    gui_toast(SD_TOAST_HEAD, text);
}

/* Said each time: a SAVE has just written an encrypted save as an unencrypted one (#2577). */
static void sd_toast_converted(const char *dir) {
    const char *leaf = sd_leaf(dir);
    char text[NK_SAVEDATA_EVENT_NAME_MAX + 160u];
    if (strlen(leaf) >= NK_SAVEDATA_EVENT_NAME_MAX) return;   /* no save a game can ask for */
    snprintf(text, sizeof text, NK_UI_STR(RUNTIME_TOAST_SAVE_CONVERTED_FORMAT), leaf);
    gui_toast(NK_UI_STR(RUNTIME_TOAST_SAVE_CONVERTED_HEAD), text);
}

/* Said each time, not once a run: a copy is never deleted without a word (sd_trim_replaced). */
static void sd_toast_trimmed(const char *dir) {
    const char *leaf = sd_leaf(dir);
    char text[NK_SAVEDATA_EVENT_NAME_MAX + 96u];
    if (strlen(leaf) >= NK_SAVEDATA_EVENT_NAME_MAX) return;   /* no save a game can ask for */
    snprintf(text, sizeof text, NK_UI_STR(RUNTIME_TOAST_KEPT_COPY_FORMAT), leaf);
    gui_toast(NK_UI_STR(RUNTIME_TOAST_KEPT_COPY_HEAD), text);
}

static void sd_note_verdict(const SavedataDir *d, int refused, int unfinished) {
    /* The save's folder, which save_leaf bounds to fewer than NK_SAVEDATA_EVENT_NAME_MAX bytes.
     * A longer name is no save a game can ask for (save_dir refuses it), only a folder a listing
     * came across, so its SAVE and LOAD cannot fail; its stderr line is the record. */
    const char *leaf = sd_leaf(d->dir);
    const size_t leaf_len = strlen(leaf);
    if (leaf_len >= NK_SAVEDATA_EVENT_NAME_MAX) return;
    size_t i = 0;
    while (i < s_sd_refused_count && strcmp(s_sd_refused[i], leaf) != 0) i++;
    if (refused == (i < s_sd_refused_count)) return;   /* no change since the last verdict */
    /* A refused directory a LOAD's recovery can use is recovered only once nothing is left
     * that a SAVE would refuse. */
    if (!refused && unfinished) return;
    if (refused) {
        if (s_sd_refused_count == s_sd_refused_cap) {
            const size_t cap = s_sd_refused_cap ? s_sd_refused_cap * 2u : 8u;
            void *grown = cap > SIZE_MAX / sizeof(*s_sd_refused)
                ? NULL : realloc(s_sd_refused, cap * sizeof(*s_sd_refused));
            if (grown) {
                s_sd_refused = (char (*)[NK_SAVEDATA_EVENT_NAME_MAX])grown;
                s_sd_refused_cap = cap;
            }
        }
        if (s_sd_refused_count < s_sd_refused_cap)
            memcpy(s_sd_refused[s_sd_refused_count++], leaf, leaf_len + 1u);
        else
            s_sd_refused_lost++;
    } else if (i != --s_sd_refused_count) {
        memcpy(s_sd_refused[i], s_sd_refused[s_sd_refused_count], NK_SAVEDATA_EVENT_NAME_MAX);
    }
    char line[NK_SAVEDATA_EVENT_LINE_MAX];
    if (nk_savedata_event_format(refused ? NK_SAVEDATA_EVENT_REFUSED : NK_SAVEDATA_EVENT_RECOVERED,
                                 leaf, (unsigned long)s_sd_refused_count + s_sd_refused_lost,
                                 line, sizeof(line)))
        sd_boot_event("%s", line);
    if (refused) {
        char text[NK_SAVEDATA_EVENT_NAME_MAX + 96u];
        snprintf(text, sizeof text, NK_UI_STR(RUNTIME_TOAST_SAVE_KEPT), leaf);
        gui_toast(SD_TOAST_HEAD, text);
    }
}

static int sd_recover(SavedataDir *d, int require_empty) {
    int unfinished;
    const int r = sd_recover_verdict(d, require_empty, &unfinished);
    sd_note_verdict(d, r == SD_RECOVER_FAILED, unfinished);
    return r;
}

/* Recover the save directory `dir` for a read or a delete. 1 when it holds a whole save (or no
 * transaction), 0 when it failed closed. A directory that does not exist has nothing to do. */
static int savedata_recover_dir(const char *dir, int require_empty) {
    SavedataDir d;
    if (!dir_exists(dir)) return 1;
    if (!sd_dir_open(&d, dir)) return 0;
    const int r = sd_recover(&d, require_empty);
    sd_dir_close(&d);
    return r != SD_RECOVER_FAILED;
}

static int savedata_recover(const char *dir) { return savedata_recover_dir(dir, 0); }

/* As savedata_recover, and no record, P or S may remain afterwards (before a partial delete). */
static int savedata_recover_settled(const char *dir) { return savedata_recover_dir(dir, 1); }

/* ---- the root lock --------------------------------------------------------------------------
 * One savedata operation at a time per Memory Stick root, across processes too: two players
 * sharing a root must never run one save directory's recovery against the other's live SAVE.
 * Taken once per top-level operation (sr_savedata_execute_sized) and held for all of it; that
 * function refuses a second operation while one is in flight, so the lock is never nested.
 * Win32: PSP/SAVEDATA/.nakagawa-savedata-lock opened with no sharing and deleted when closed.
 * POSIX: flock on the PSP/SAVEDATA directory itself (sr_cd_lock_dir). */
#ifdef _WIN32
static HANDLE s_sd_lock = NULL;
#elif defined(SR_CD_BACKEND_3DS)
static atomic_flag s_sd_sdmc_busy = ATOMIC_FLAG_INIT;
#else
static int s_sd_lock_fd = -1;
#endif

enum { SD_LOCK_HELD = 1, SD_LOCK_NONE = 0, SD_LOCK_BUSY = -1 };

/* create: make PSP/SAVEDATA first when it is missing (a SAVE); otherwise a missing PSP/SAVEDATA
 * means there is no save data at all and nothing to lock (SD_LOCK_NONE). */
static int savedata_lock(int create) {
#ifdef SR_CD_BACKEND_3DS
    (void)create;
    /* Horizon runs one foreground game. Within the process this flag also
     * excludes a second utility operation. SDMC has no interprocess flock. */
    if (atomic_flag_test_and_set_explicit(&s_sd_sdmc_busy, memory_order_acquire))
        return SD_LOCK_BUSY;
    return SD_LOCK_HELD;
#else
    char root[PATH_MAX];
    if (!savedata_root(root, sizeof(root))) return SD_LOCK_BUSY;
    if (!dir_exists(root)) {
        if (!create) return SD_LOCK_NONE;
        if (!mkdirs(root)) return SD_LOCK_BUSY;
    }
#ifdef _WIN32
    char path[PATH_MAX];
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!path_join(path, sizeof(path), root, SAVEDATA_LOCK_NAME) ||
        !ms_canonical_root(canonical_root, sizeof(canonical_root) / sizeof(wchar_t)))
        return SD_LOCK_BUSY;
    SavedataDir d;
    memset(&d, 0, sizeof(d));
    snprintf(d.dir, sizeof(d.dir), "%s", root);
    memcpy(d.canonical_root, canonical_root, sizeof(canonical_root));
    HANDLE h;
    DWORD err = 0;
    if (!sd_win_open(&d, SAVEDATA_LOCK_NAME, GENERIC_READ | GENERIC_WRITE | DELETE,
                     FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, OPEN_ALWAYS, 0, &h, &err)) {
        if (err == ERROR_SHARING_VIOLATION)
            fprintf(stderr, "savedata: the Memory Stick's save data is in use by another savedata "
                    "operation (%s)\n", path);
        else
            fprintf(stderr, "savedata: cannot take the save data lock %s (error %lu; a link "
                    "there, or one above it, is refused)\n", path, (unsigned long)err);
        return SD_LOCK_BUSY;
    }
    s_sd_lock = h;
#elif defined(SR_CD_BACKEND_POSIX_AT)
    sr_cd_root r;
    int fd = -1;
    if (sr_cd_root_open(ms_root(), &r) != SR_CD_OK) return SD_LOCK_BUSY;
    sr_cd_status st = sr_cd_lock_dir(&r, "PSP/SAVEDATA", &fd);
    sr_cd_root_close(&r);
    if (st == SR_CD_UNSUPPORTED_HOST) {
        /* The file system has no locks: one process still works, but two sharing this root
         * are not kept apart. Said once, not refused: refusing would stop every save. */
        static int said;
        if (!said++)
            fprintf(stderr, "savedata: %s offers no file locks; two programs sharing this "
                    "Memory Stick folder are not kept from saving at the same time\n", root);
        return SD_LOCK_NONE;
    }
    if (st != SR_CD_OK) {
        fprintf(stderr, "savedata: the Memory Stick's save data is in use by another savedata "
                "operation (%s: %s)\n", root, sr_cd_status_name(st));
        return SD_LOCK_BUSY;
    }
    s_sd_lock_fd = fd;
#else
    return SD_LOCK_BUSY;
#endif
    return SD_LOCK_HELD;
#endif
}

static void savedata_unlock(int held) {
    if (held != SD_LOCK_HELD) return;
#ifdef _WIN32
    if (s_sd_lock) CloseHandle(s_sd_lock);
    s_sd_lock = NULL;
#elif defined(SR_CD_BACKEND_3DS)
    atomic_flag_clear_explicit(&s_sd_sdmc_busy, memory_order_release);
#elif defined(SR_CD_BACKEND_POSIX_AT)
    sr_cd_unlock_dir(s_sd_lock_fd);
    s_sd_lock_fd = -1;
#endif
}

/* Storage boundary: PSP serialization/crypto can be inserted by replacing these operations;
 * dialog and guest-memory code never depends on the host filesystem representation. */
typedef struct SavedataStorageOps {
    int (*prepare)(const char *dir);
    int (*read)(const char *dir, const char *name, uint8_t *data, uint32_t cap, uint32_t *size);
} SavedataStorageOps;

static const SavedataStorageOps s_storage = { mkdirs, host_read_file };

/* ---- minimal PARAM.SFO writer (PSF v1.1) -------------------------------------------------- */
typedef struct { const char *key; uint16_t fmt; uint32_t len, maxlen; const void *val; } SfoEnt;

static SfoEnt sfo_str_entry(const char *key, const char *val, uint32_t maxlen) {
    if (!val) val = "";
    size_t slen = strlen(val);
    if (maxlen > 0 && slen >= (size_t)maxlen) {
        slen = (size_t)maxlen - 1u;
    }
    uint32_t len = maxlen > 0 ? (uint32_t)slen + 1u : 0u;
    return (SfoEnt){key, 0x0204, len, maxlen, val};
}

/* The PARAM.SFO a SAVE writes, built in memory (the caller frees it); the SAVE transaction
 * stages it like every other member. */
static uint8_t *sfo_build(const char *title, const char *saveTitle, const char *detail,
                          const char *saveDir, uint32_t parental, const char *fileName,
                          char (*others)[14], unsigned other_count, uint32_t *size_out) {
    static uint8_t params[128], filelist[SAVEDATA_SECURE_MAX * 32u];   /* zeroed secure blocks */
    /* FILE_LIST entry 0: {char name[13]; u8 hash[16]; u8 pad[3]} -- records the data file
     * (hash left zero; we don't encrypt). `others` are the files an encrypted save had besides it. */
    memset(filelist, 0, sizeof(filelist));
    unsigned listed = 0;
    if (fileName && fileName[0]) {
        size_t fl = strlen(fileName); if (fl > 12) fl = 12;
        memcpy(filelist, fileName, fl);
        listed = 1;
    }
    for (unsigned i = 0; i < other_count && listed < SAVEDATA_SECURE_MAX; i++) {
        if (fileName && sd_stricmp(others[i], fileName) == 0) continue;
        memcpy(filelist + 32u * listed++, others[i], strlen(others[i]));
    }
    char cat[4] = "MS";
    uint32_t pl = parental;
    SfoEnt e[8];
    int n = 0;
    /* keys must be sorted alphabetically */
    e[n++] = sfo_str_entry("CATEGORY",           cat, 4);
    e[n++] = (SfoEnt){"PARENTAL_LEVEL",          0x0404, 4, 4, &pl};
    e[n++] = sfo_str_entry("SAVEDATA_DETAIL",    detail, 1024);
    e[n++] = sfo_str_entry("SAVEDATA_DIRECTORY", saveDir, 64);
    e[n++] = (SfoEnt){"SAVEDATA_FILE_LIST",      0x0004, sizeof(filelist), sizeof(filelist), filelist};
    e[n++] = (SfoEnt){"SAVEDATA_PARAMS",         0x0004, sizeof(params), sizeof(params), params};
    e[n++] = sfo_str_entry("SAVEDATA_TITLE",     saveTitle, 128);
    e[n++] = sfo_str_entry("TITLE",              title, 128);

    uint32_t keyOff[8], keySize = 0, dataOff[8], dataSize = 0;
    for (int i = 0; i < n; i++) {
        if (e[i].len > e[i].maxlen) return NULL;
        keyOff[i] = keySize; keySize += (uint32_t)strlen(e[i].key) + 1;
        dataOff[i] = dataSize; dataSize += (e[i].maxlen + 3) & ~3u;
    }
    uint32_t keyStart = 20 + 16u * (uint32_t)n;
    uint32_t dataStart = (keyStart + keySize + 3) & ~3u;
    uint32_t totalAlloc = dataStart + dataSize;

    uint8_t *buf = (uint8_t *)calloc(1, totalAlloc);
    if (!buf) return NULL;
    memcpy(buf, "\0PSF", 4);
    *(uint32_t *)(buf + 4) = 0x0101;
    *(uint32_t *)(buf + 8) = keyStart;
    *(uint32_t *)(buf + 12) = dataStart;
    *(uint32_t *)(buf + 16) = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        uint8_t *ix = buf + 20 + 16 * i;
        *(uint16_t *)(ix + 0) = (uint16_t)keyOff[i];
        *(uint16_t *)(ix + 2) = e[i].fmt;
        *(uint32_t *)(ix + 4) = e[i].len;
        *(uint32_t *)(ix + 8) = e[i].maxlen;
        *(uint32_t *)(ix + 12) = dataOff[i];
        strcpy((char *)(buf + keyStart + keyOff[i]), e[i].key);
        if (e[i].fmt == 0x0204) {
            uint32_t payload = e[i].len > 0 ? e[i].len - 1u : 0u;
            if (payload > 0) {
                memcpy(buf + dataStart + dataOff[i], e[i].val, payload);
            }
            /* The preflight above proved len <= maxlen, so payload < maxlen for
             * every slot that has capacity at all.  A zero-capacity slot has no
             * terminator byte to write: writing one unconditionally would put a
             * byte into the NEXT entry's slot, or past the allocation entirely
             * when the zero-capacity entry is last.  No caller passes maxlen 0
             * today; the guard is what keeps that true of the helper rather than
             * only of its current call sites. */
            if (e[i].maxlen > 0) {
                buf[dataStart + dataOff[i] + payload] = '\0';
            }
        } else {
            memcpy(buf + dataStart + dataOff[i], e[i].val, e[i].len);
        }
    }
    *size_out = totalAlloc;
    return buf;
}

/* ---- save times (#1387) -------------------------------------------------------------------
 * A listing is the same on every host and every run for the same files:
 *  - names come back sorted bytewise (savedata_sorted_names), not in host readdir order;
 *  - a save's time is its PARAM.SFO's modification time, else its directory's, as PPSSPP's
 *    SavedataParam::GetSaveInfo takes it ("like the savedata manager does"); a file's time is
 *    its own modification time;
 *  - the created, accessed and modified fields all carry that one time. Host st_ctime means
 *    "inode changed" on POSIX and "created" on Win32, and st_atime moves whenever a host reads
 *    the file, so either would make a listing depend on the host and on earlier reads;
 *  - the time is shown in the console's time zone and daylight-saving setting, the ones the
 *    RTC's local time uses, never the host process's zone; whole seconds.
 * And a SAVE stamps what it writes with the PC's date (sr_savedata_stamp_tick), so FOCUS_LATEST
 * and the dates in the list stay right across runs. The game's own calendar (sceRtc) runs ahead of
 * it in fast forward and falls behind in a pause (#5638). On the deterministic clock the stamp is
 * that calendar's, so two runs write the same dates.
 * UNMEASURED on a PSP: which times its LIST reports, and its FAT order. */
uint64_t sr_savedata_stamp_tick(void);              /* src/rt/hle.c: microseconds since 0001 */
int32_t sr_savedata_console_offset_minutes(void);   /* src/rt/hle.c: zone + daylight saving */
#define SAVEDATA_RTC_UNIX_EPOCH_TICK 62135596800000000ull   /* 1970-01-01 as an RTC tick */

/* The date to stamp a save with, in whole seconds since 1970-01-01 UTC (0 before it). */
static int64_t savedata_stamp_unix_seconds(void) {
    uint64_t tick = sr_savedata_stamp_tick();
    return tick > SAVEDATA_RTC_UNIX_EPOCH_TICK
        ? (int64_t)((tick - SAVEDATA_RTC_UNIX_EPOCH_TICK) / 1000000u) : 0;
}

/* ScePspDateTime (16 bytes: u16 year, month, day, hour, minute, second; u32 microsecond) for
 * an instant in seconds since 1970-01-01 UTC, in the console's local time. The civil date is
 * computed here (days-from-civil inverse), not by the host's localtime, which applies the host
 * process's zone. */
typedef struct {
    int64_t year, month, day, hour, minute, second;   /* all 0 when the year does not fit 16 bits */
} SdCivilTime;

/* Years 0 to 65535 lie within about 2.1e12 seconds of 1970 and a zone offset within 1.3e11
 * (32-bit minutes), so any time beyond 1e13 seconds already maps to the zero date. A host file
 * system that stores 64-bit seconds (tmpfs, btrfs) can report one near INT64_MIN or INT64_MAX;
 * answering it here keeps the offset addition and the negation below inside int64_t (#3426). */
#define SD_CIVIL_SECONDS_LIMIT 10000000000000ll

static void sd_civil_time(int64_t unix_seconds, SdCivilTime *c) {
    if (unix_seconds > SD_CIVIL_SECONDS_LIMIT || unix_seconds < -SD_CIVIL_SECONDS_LIMIT) {
        memset(c, 0, sizeof(*c));
        return;
    }
    int64_t t = unix_seconds + (int64_t)sr_savedata_console_offset_minutes() * 60;
    int64_t days = t >= 0 ? t / 86400 : -((-t + 86399) / 86400);
    int64_t secs = t - days * 86400;
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1;
    int64_t month = mp < 10 ? mp + 3 : mp - 9;
    int64_t year = yoe + era * 400 + (month <= 2);
    if (year < 0 || year > 0xffff) year = 0, month = 0, day = 0, secs = 0;
    c->year = year;
    c->month = month;
    c->day = day;
    c->hour = secs / 3600;
    c->minute = secs / 60 % 60;
    c->second = secs % 60;
}

static void put_psp_time(uint32_t addr, int64_t unix_seconds) {
    SdCivilTime c;
    sd_civil_time(unix_seconds, &c);
    MEM_W16(addr + 0, (uint16_t)c.year);
    MEM_W16(addr + 2, (uint16_t)c.month); MEM_W16(addr + 4, (uint16_t)c.day);
    MEM_W16(addr + 6, (uint16_t)c.hour); MEM_W16(addr + 8, (uint16_t)c.minute);
    MEM_W16(addr + 10, (uint16_t)c.second); MEM_W32(addr + 12, 0);
}

/* The three ScePspDateTime fields of a listing entry (created, accessed, modified), all one
 * time (see above). */
static void put_psp_times(uint32_t addr, int64_t unix_seconds) {
    put_psp_time(addr + 0, unix_seconds);
    put_psp_time(addr + 16, unix_seconds);
    put_psp_time(addr + 32, unix_seconds);
}

static void wr_fixed(uint32_t addr, const char *s, int n) {
    size_t slen = s ? strlen(s) : 0;
    for (int i = 0; i < n; i++) MEM_W8(addr + (uint32_t)i, (size_t)i < slen ? (uint8_t)s[i] : 0);
}

/* ---- minimal PARAM.SFO reader --------------------------------------------------------------
 * Load must hand the SFO strings BACK to the game (PPSSPP SavedataParam::LoadSFO): games keep
 * their profile/pilot name in SAVEDATA_TITLE and read sfoParam after a load -- without this
 * the name they saved comes back empty. */
static void wr_guest_bytes(uint32_t addr, const uint8_t *v, uint32_t len, uint32_t cap) {
    if (len > cap) len = cap;
    for (uint32_t i = 0; i < len; i++) MEM_W8(addr + i, v[i]);
    for (uint32_t i = len; i < cap; i++) MEM_W8(addr + i, 0);
}

/* A save's PARAM.SFO, spelled `name` on disk, read whole through one contained open
 * (host_read_exact, the containment verification guest data files get), so the size checked is
 * the size of the bytes read: a file larger than SFO_READ_MAX, or than 4 GiB, is refused on every
 * host, never read as a prefix. The buffer is the file's own size, so a PARAM.SFO of a few KiB never needs a
 * SFO_READ_MAX block, which a small or fragmented host heap (a New 3DS) may not have (#4163).
 * Sets *out to the bytes (the caller frees them) with the index table already checked against
 * the file size, or to NULL when there is no usable SFO. The index table is a file envelope of
 * its own: it is rejected before any entry is read, so a forged count cannot make a parser walk
 * a truncated table. Returns 0 when the host could not allocate the buffer, or cannot open or read
 * a file that is there (another program holds it, #5893): that says nothing about the save, and
 * the caller reports it as the host's failure, never as a damaged save. */
#define SFO_READ_MAX (1u << 20)
static int sfo_read_as(const char *dir, const char *name, uint8_t **out, uint32_t *size_out) {
    uint32_t n = 0;
    uint8_t *b = NULL;
    *out = NULL;
    const int got = host_read_whole(dir, name, NULL, SFO_READ_MAX, &b, &n);
    if (got == HOST_READ_NO_MEMORY) {
        fprintf(stderr, "savedata: the host could not allocate %u bytes to read %s/%s\n",
                (unsigned)n, dir, name);
        return 0;
    }
    if (got == HOST_READ_NO_ACCESS) {
        fprintf(stderr, "savedata: %s/%s is there, but the host cannot open or read it\n", dir, name);
        return 0;
    }
    uint32_t keyStart, dataStart, cnt;
    if (got != HOST_READ_OK || n <= 20 || memcmp(b, "\0PSF", 4) != 0) {
        free(b);
        return 1;
    }
    memcpy(&keyStart, b + 8, 4); memcpy(&dataStart, b + 12, 4); memcpy(&cnt, b + 16, 4);
    if (keyStart > n || dataStart > n || cnt > (n - 20u) / 16u) {
        free(b);
        return 1;
    }
    *size_out = n;
    *out = b;
    return 1;
}

static int sfo_read(const char *dir, uint8_t **out, uint32_t *size_out) {
    return sfo_read_as(dir, "PARAM.SFO", out, size_out);
}

/* Index entry `i` of an SFO sfo_read returned: 1 with its key, format and value when the key and
 * the value both lie inside the file and the key is terminated there, else 0 (the entry is
 * skipped). The one bounds check every SFO reader here goes through. */
static int sfo_index_entry(const uint8_t *b, uint32_t n, uint32_t i, const char **key_out,
                           uint16_t *fmt_out, const uint8_t **val_out, uint32_t *len_out) {
    uint32_t keyStart, dataStart;
    memcpy(&keyStart, b + 8, 4); memcpy(&dataStart, b + 12, 4);
    const uint8_t *ix = b + 20 + 16 * i;
    uint16_t keyOff, fmt; uint32_t len, dataOff;
    memcpy(&keyOff, ix + 0, 2); memcpy(&fmt, ix + 2, 2);
    memcpy(&len, ix + 4, 4); memcpy(&dataOff, ix + 12, 4);
    uint64_t keyPos = (uint64_t)keyStart + keyOff;
    uint64_t dataPos = (uint64_t)dataStart + dataOff;
    if (keyPos >= (uint64_t)n || dataPos > (uint64_t)n ||
        (uint64_t)len > (uint64_t)n - dataPos) return 0;
    const uint8_t *keyBytes = b + (size_t)keyPos;
    size_t keyRemain = (size_t)((uint64_t)n - keyPos), keyLen = 0;
    while (keyLen < keyRemain && keyBytes[keyLen] != '\0') keyLen++;
    if (keyLen == keyRemain) return 0;  /* unterminated key */
    *key_out = (const char *)keyBytes;
    *fmt_out = fmt;
    *val_out = b + (size_t)dataPos;
    *len_out = len;
    return 1;
}

static uint32_t sfo_index_count(const uint8_t *b) {
    uint32_t cnt;
    memcpy(&cnt, b + 16, 4);
    return cnt;
}

/* Find `key` in an SFO sfo_read returned: the first entry of that name. */
static int sfo_find(const uint8_t *b, uint32_t n, const char *key, uint16_t *fmt_out,
                    const uint8_t **val_out, uint32_t *len_out) {
    const uint32_t cnt = sfo_index_count(b);
    for (uint32_t i = 0; i < cnt; i++) {
        const char *k;
        uint16_t fmt;
        const uint8_t *val;
        uint32_t len;
        if (!sfo_index_entry(b, n, i, &k, &fmt, &val, &len) || strcmp(k, key) != 0) continue;
        *fmt_out = fmt;
        *val_out = val;
        *len_out = len;
        return 1;
    }
    return 0;
}

/* The save's encryption mode: the first byte of PARAM.SFO's SAVEDATA_PARAMS, which is 0 for an
 * unencrypted save and 0x01, 0x21 or 0x41 for one the PSP encrypted (PPSSPP
 * SavedataParam::GetSaveCryptMode, revision c9e2afb6: "save created in PPSSPP and not encrypted
 * has '0' in SAVEDATA_PARAMS"). No SFO at all, or a well-formed one without that entry, reads
 * as unencrypted, as there. Every file whose name is PARAM.SFO in any mix of capital and small
 * letters counts, since a copy to a case-sensitive host can spell it "param.sfo" (#5893): of two
 * that differ only in letters, one marked encrypted is enough. Returns 0 when the mode is not known:
 * a PARAM.SFO is there but is damaged or truncated, which proves nothing about the data beside it;
 * -1 when the host could not list the directory, open or read the file, or allocate the memory for
 * it, which says nothing about the save at all (#4163).
 * With `sfo` it also hands back the file that marks the save encrypted (the caller frees it; NULL when
 * the mode is 0), its size in *sfo_n and how many spellings of PARAM.SFO there are in *spellings. */
static int savedata_crypt_sfo(const char *dir, uint8_t *mode, uint8_t **sfo, uint32_t *sfo_n,
                              unsigned *spellings) {
    char **names = NULL;
    size_t count = 0;
    int known = 1;
    *mode = 0;
    if (sfo) { *sfo = NULL; *spellings = 0; }
    if (!savedata_sorted_names(dir, &names, &count)) return -1;
    for (size_t i = 0; i < count; i++) {
        uint32_t n = 0, len = 0;
        uint16_t fmt = 0;
        const uint8_t *val = NULL;
        uint8_t *b = NULL;
        if (sd_stricmp(names[i], "PARAM.SFO") != 0) continue;
        if (sfo) ++*spellings;
        if (*mode) continue;
        if (!sfo_read_as(dir, names[i], &b, &n)) known = -1;
        else if (!b && known > 0) known = 0;
        if (b && sfo_find(b, n, "SAVEDATA_PARAMS", &fmt, &val, &len) && len > 0) *mode = val[0];
        if (*mode && sfo) {
            *sfo = b;
            *sfo_n = n;
            continue;
        }
        free(b);
    }
    free_names(names, count);
    return *mode ? 1 : known;
}

static int savedata_crypt_mode(const char *dir, uint8_t *mode) {
    return savedata_crypt_sfo(dir, mode, NULL, NULL, NULL);
}

/* Whether the existing save directory `dir` holds the member `name`: 1 it does, 0 it does not, -1
 * not known (the directory cannot be opened, or something other than a regular file has that
 * name, or a file whose name differs from `name` only in case, as one copied from a FAT
 * Memory Stick to a case-sensitive host can). A directory without its PARAM.SFO is a damaged
 * save on the PSP (ERR_LOAD_DATA_BROKEN). */
static int savedata_member_state(const char *dir, const char *name) {
    SavedataDir d;
    SdContent c;
    if (!sd_dir_open(&d, dir)) return -1;
    const int known = sd_content(&d, name, &c);
    sd_dir_close(&d);
    if (!known) return -1;
    if (c.present) return 1;
    char **names = NULL;
    size_t count = 0;
    if (!savedata_sorted_names(dir, &names, &count)) return -1;
    int state = 0;
    for (size_t i = 0; i < count; i++)
        if (sd_stricmp(names[i], name) == 0) state = -1;
    free_names(names, count);
    return state;
}

/* A save this runtime cannot decrypt is never handed back as data, and never replaced or
 * deleted either: it may be the only copy of a save the player brought from a PSP. A save whose
 * PARAM.SFO is damaged is treated the same way, since it may be one. Logged on every
 * refusal. Returns SD_CRYPT_HOST_FAILURE when the host ran out of memory, or could not open or read
 * the file, before the question could be answered: the operation fails as the host's access error,
 * not as a damaged save, because a game told its save is damaged may offer to overwrite it (#4163,
 * #5893). SD_CRYPT_READABLE is a save in a mode nk_psp_savecrypt.c reads, whose PARAM.SFO the caller
 * gets (savedata_crypt_sfo). */
enum { SD_CRYPT_PLAIN = 0, SD_CRYPT_REFUSED = 1, SD_CRYPT_HOST_FAILURE = 2, SD_CRYPT_READABLE = 3 };
static int savedata_crypt_kind(const char *dir, const char *what, uint8_t *flag, uint8_t **sfo,
                               uint32_t *sfo_n, unsigned *spellings) {
    const int known = savedata_crypt_sfo(dir, flag, sfo, sfo_n, spellings);
    if (known < 0) {
        fprintf(stderr, "savedata: %s failed: the host could not read %s/PARAM.SFO; the "
                "save is left exactly as it is\n", what, dir);
        return SD_CRYPT_HOST_FAILURE;
    }
    if (!known) {
        fprintf(stderr, "savedata: %s refused: %s has a PARAM.SFO that cannot be read, so the save "
                "may be encrypted; it is left exactly as it is\n", what, dir);
        sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED));
        return SD_CRYPT_REFUSED;
    }
    if (!*flag) return SD_CRYPT_PLAIN;
    if (nk_savecrypt_mode(*flag)) return SD_CRYPT_READABLE;
    fprintf(stderr, "savedata: %s refused: %s is an encrypted save in a mode this project does not "
            "know (SAVEDATA_PARAMS mode 0x%02x); the save is left unchanged\n", what, dir, (unsigned)*flag);
    free(*sfo);
    *sfo = NULL;
    sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED));
    return SD_CRYPT_REFUSED;
}

/* DELETE's and ERASE's question: an encrypted save is not deleted from, in any mode. */
static int savedata_encrypted(const char *dir, const char *what) {
    uint8_t flag = 0, *sfo = NULL;
    uint32_t sfo_n = 0;
    unsigned spellings = 0;
    const int kind = savedata_crypt_kind(dir, what, &flag, &sfo, &sfo_n, &spellings);
    if (kind != SD_CRYPT_READABLE) return kind;
    free(sfo);
    fprintf(stderr, "savedata: %s refused: %s is an encrypted save (SAVEDATA_PARAMS mode 0x%02x); "
            "this project reads such a save but does not delete from it, so the save is left "
            "unchanged\n", what, dir, (unsigned)flag);
    sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED_KEPT));
    return SD_CRYPT_REFUSED;
}

/* ---- an encrypted save (#2577) --------------------------------------------------------------------
 * A PSP encrypts what a game saves, and so does PPSSPP unless it is set not to. PARAM.SFO says it
 * twice: SAVEDATA_PARAMS's first byte names the mode, and SAVEDATA_FILE_LIST holds the name and the
 * hash of each encrypted file. Modes 1, 3 and 5 are read here (nk_psp_savecrypt.h). Modes 3 and 5
 * need the game's own key, which the game passes with each request (SDP_key).
 *
 * The hash comes first: a file is decrypted only when the list's hash fits its bytes under this
 * game's key, and only then does the game get any of it. A changed or cut file, another game's save
 * and a missing key all end as the PSP's own error for broken data, with nothing written.
 *
 * A file the list does not name is one the game saved without encryption: READDATA, the mode for
 * those, reads it as it is, once PARAM.SFO's own hashes prove that the list is whole: a damaged list
 * could have lost the name of an encrypted file. Any other read of it is refused as broken.
 *
 * UNMEASURED on a PSP, each following PPSSPP v2.0 (30ac244e064748164c2ea4a135a597761aa1ab63,
 * Core/Dialog/SavedataParam.cpp) or, where named, a choice of this project:
 *  - which mode a PSP picks when it writes, and a save a PSP wrote read back here (a known answer);
 *  - dataSize after a LOAD: the file's size less its header, so with the zeros that fill its last
 *    block. Where only those zeros do not fit the game's buffer they are left out (this project's
 *    choice: a PSP must load what it saved, and the file does not say how long the data was);
 *  - the error for a wrong or missing key. PPSSPP loads a file whose hash is wrong anyway: this does
 *    not;
 *  - whether a PSP checks PARAM.SFO's own hashes at a LOAD. For a listed file they are not checked
 *    here: the list's hash is bound to the file and the key, so a changed list only makes it fail.
 *    For a file the list does not name they are, in the order PPSSPP makes them;
 *  - READDATA of a listed file: PPSSPP gives the game the encrypted bytes, this the decrypted data;
 *  - FILES: the size of a listed file without its header (do_files). */
typedef struct {
    int mode;                /* 1, 3 or 5; 0 when no encrypted save is open */
    uint8_t *sfo;            /* the PARAM.SFO that marks the save encrypted */
    uint32_t sfo_n;
    const uint8_t *list;     /* SAVEDATA_FILE_LIST in it, or NULL */
    uint32_t entries;        /* its entries, used or not */
    unsigned spellings;      /* files called PARAM.SFO in any mix of capital and small letters */
    int has_key;
    uint8_t key[16];
    NkKeystore *keys;        /* the built-in rows */
    uint8_t *file;           /* the last file save_crypt_read decrypted: its header, then its data */
    /* For a SAVE over it (save_crypt_plan): the listed files it does not write, with their NUL. */
    char others[SAVEDATA_SECURE_MAX][14];
    unsigned other_count;
} SaveCrypt;
/* One, like the operation it belongs to (s_sd_flight): closed when the operation ends, so a guest
 * thread that ends inside a SAVE leaves no key and no buffer behind. */
static SaveCrypt s_sd_crypt;

#define SAVE_LIST_ENTRY 32u      /* { char name[13]; u8 hash[16]; u8 pad[3] } */
#define SAVE_LIST_NAME  13u

static void save_crypt_close(void) {
    free(s_sd_crypt.file);
    free(s_sd_crypt.sfo);
    nk_keystore_free(s_sd_crypt.keys);
    nk_secure_zero(&s_sd_crypt, sizeof(s_sd_crypt));
}

/* Take over an encrypted save's PARAM.SFO (savedata_crypt_sfo's), with the list in it. */
static void save_crypt_adopt(uint8_t flag, uint8_t *sfo, uint32_t sfo_n, unsigned spellings) {
    SaveCrypt *c = &s_sd_crypt;
    uint32_t len = 0;
    uint16_t fmt = 0;
    const uint8_t *list = NULL;
    c->mode = nk_savecrypt_mode(flag);
    c->sfo = sfo;
    c->sfo_n = sfo_n;
    c->spellings = spellings;
    if (sfo_find(sfo, sfo_n, "SAVEDATA_FILE_LIST", &fmt, &list, &len) && len >= SAVE_LIST_ENTRY) {
        c->list = list;
        c->entries = len / SAVE_LIST_ENTRY < SAVEDATA_SECURE_MAX ? len / SAVE_LIST_ENTRY : SAVEDATA_SECURE_MAX;
    }
}

/* What kind of save `dir` holds for an operation that reads or replaces its files (savedata_crypt_kind),
 * with s_sd_crypt open when it is SD_CRYPT_READABLE. `size` is the request block's: only the newest
 * form has a place for the key. */
static int save_crypt_open(const char *dir, const char *what, uint32_t param, uint32_t size) {
    SaveCrypt *c = &s_sd_crypt;
    uint8_t flag = 0, *sfo = NULL;
    uint32_t sfo_n = 0;
    unsigned spellings = 0;
    save_crypt_close();
    const int kind = savedata_crypt_kind(dir, what, &flag, &sfo, &sfo_n, &spellings);
    if (kind != SD_CRYPT_READABLE) return kind;
    save_crypt_adopt(flag, sfo, sfo_n, spellings);
    c->keys = nk_keystore_create();
    if (!c->keys || nk_keystore_load_builtin(c->keys, NULL, 0) != NK_PSP_OK) {
        fprintf(stderr, "savedata: %s failed: the host has no memory to read the encrypted save %s; the "
                "save is left exactly as it is\n", what, dir);
        save_crypt_close();
        return SD_CRYPT_HOST_FAILURE;
    }
    if (size >= SDP_key + sizeof(c->key)) {
        for (uint32_t i = 0; i < sizeof(c->key); i++) c->key[i] = MEM_R8(param + SDP_key + i);
        c->has_key = 1;
    }
    return SD_CRYPT_READABLE;
}

/* The name of a list entry, "" for an unused one. */
static void save_list_entry_name(const uint8_t *entry, char out[14]) {
    memcpy(out, entry, SAVE_LIST_NAME);
    out[SAVE_LIST_NAME] = '\0';
}

/* The open save's first list entry for `name`, in any mix of capital and small letters; NULL when
 * the list does not name it. */
static const uint8_t *save_crypt_entry(const char *name) {
    for (uint32_t i = 0; i < s_sd_crypt.entries; i++) {
        const uint8_t *entry = s_sd_crypt.list + i * SAVE_LIST_ENTRY;
        char listed[14];
        save_list_entry_name(entry, listed);
        if (listed[0] && sd_stricmp(listed, name) == 0) return entry;
    }
    return NULL;
}

/* Whether the open save's list is proven whole, by the hashes PARAM.SFO keeps of itself: then a file it
 * does not name was saved without encryption. */
static int save_crypt_list_whole(void) {
    const SaveCrypt *c = &s_sd_crypt;
    const uint8_t *params = NULL;
    uint32_t len = 0;
    uint16_t fmt = 0;
    NkPspCtx ctx;
    nk_psp_ctx_init(&ctx, c->keys);
    return c->list && sfo_find(c->sfo, c->sfo_n, "SAVEDATA_PARAMS", &fmt, &params, &len) &&
           nk_savecrypt_check_sfo(&ctx, c->sfo, c->sfo_n, (size_t)(params - c->sfo)) == NK_PSP_OK;
}

/* save_crypt_read's results. */
enum { CRYPT_READ_OK, CRYPT_READ_NOT_FOUND, CRYPT_READ_HOST_FAILURE, CRYPT_READ_TOO_LARGE, CRYPT_READ_BROKEN };

/* Read `name`, a file of the open save with the list entry `entry`, check its hash and decrypt it.
 * `most` bounds the data, without the file's header. On CRYPT_READ_OK *data and *size are the
 * decrypted bytes, which live in s_sd_crypt.file until the next call; otherwise nothing decrypted is
 * left anywhere. Every refusal is logged. */
static int save_crypt_read(const char *dir, const char *name, const uint8_t *entry, uint32_t most,
                           const char *what, const uint8_t **data, uint32_t *size) {
    SaveCrypt *c = &s_sd_crypt;
    uint32_t n = 0;
    size_t written = 0;
    *data = NULL;
    *size = 0;
    free(c->file);
    c->file = NULL;
    /* The data's last block is filled up in the file, and the header stands before it. */
    uint64_t cap = ((uint64_t)most + 15u) / 16u * 16u + NK_SAVECRYPT_HEADER;
    if (cap > NK_SAVECRYPT_FILE_MAX) cap = NK_SAVECRYPT_FILE_MAX;
    const int got = host_read_whole(dir, name, NULL, (uint32_t)cap, &c->file, &n);
    if (got == HOST_READ_NOT_FOUND) return CRYPT_READ_NOT_FOUND;
    if (got == HOST_READ_NO_ACCESS || got == HOST_READ_NO_MEMORY) {
        fprintf(stderr, "savedata: %s failed: %s/%s is there, but the host cannot %s it; the save is left "
                "exactly as it is\n", what, dir, name, got == HOST_READ_NO_MEMORY ? "find the memory for" : "read");
        return CRYPT_READ_HOST_FAILURE;
    }
    if (got == HOST_READ_TOO_LARGE) {
        fprintf(stderr, "savedata: %s refused: the encrypted file %s/%s has %u bytes, more than the %u this "
                "request can take; the save is left unchanged\n", what, dir, name, (unsigned)n, (unsigned)cap);
        return CRYPT_READ_TOO_LARGE;
    }
    NkPspCtx ctx;
    nk_psp_ctx_init(&ctx, c->keys);
    const uint8_t *key = c->has_key ? c->key : NULL, *hash = entry + SAVE_LIST_NAME;
    int rc = got != HOST_READ_OK ? nk_psp_fail(&ctx, NK_PSP_ERR_INPUT, NULL, "it could not be read in full")
           : nk_savecrypt_check_file(&ctx, c->mode, key, c->file, n, hash);
    if (rc == NK_PSP_OK)
        rc = nk_savecrypt_decrypt(&ctx, c->mode, key, c->file, n, c->file + NK_SAVECRYPT_HEADER,
                                  n - NK_SAVECRYPT_HEADER, &written);
    if (rc == NK_PSP_OK) {
        *data = c->file + NK_SAVECRYPT_HEADER;
        *size = (uint32_t)written;
        return CRYPT_READ_OK;
    }
    free(c->file);
    c->file = NULL;
    fprintf(stderr, "savedata: %s refused: the encrypted file %s/%s cannot be used: %s; the save is left "
            "unchanged\n", what, dir, name, ctx.message);
    /* A missing row is a build without its keys, never a broken save. */
    return rc == NK_PSP_ERR_MISSING_KEY || rc == NK_PSP_ERR_INTERNAL ? CRYPT_READ_HOST_FAILURE
                                                                     : CRYPT_READ_BROKEN;
}

/* How many of the `size` bytes a game gets in a buffer of `cap`: all of them, or `cap` when what does
 * not fit is only zeros that can have filled up the last block of an encrypted file; 0xffffffff when
 * the data does not fit. */
#define SAVE_DOES_NOT_FIT UINT32_MAX
static uint32_t save_data_fit(const uint8_t *data, uint32_t size, uint32_t cap) {
    if (size <= cap) return size;
    if (size % 16u != 0u || size - cap >= 16u) return SAVE_DOES_NOT_FIT;
    for (uint32_t i = cap; i < size; i++)
        if (data[i]) return SAVE_DOES_NOT_FIT;
    return cap;
}

/* A file that a SAVE over an encrypted save decrypted can still end in the zeros that filled its last
 * block, as far past the game's buffer as save_data_fit allows: then the game gets its `cap` bytes, as it
 * did while the file was encrypted. Any other file that is too large stays HOST_READ_TOO_LARGE. */
static int load_padded(const char *dir, const char *name, uint32_t buf, uint32_t cap, uint32_t *size) {
    uint8_t *whole = NULL;
    uint32_t n = 0;
    int got = host_read_whole(dir, name, NULL, *size, &whole, &n);
    if (got == HOST_READ_NO_MEMORY || got == HOST_READ_NO_ACCESS) return HOST_READ_NO_ACCESS;
    if (got == HOST_READ_OK && save_data_fit(whole, n, cap) == cap) {
        sr_guest_vram_write_prepare_bytes(buf, cap);
        memcpy(SR_HOST(buf), whole, cap);
        sr_guest_vram_write_commit_bytes(buf, cap);
        *size = cap;
    } else {
        got = HOST_READ_TOO_LARGE;
    }
    free(whole);
    return got;
}

/* The data file `name` of the open save (save_crypt_open) for a LOAD into `cap` bytes. Returns 0 or the
 * LOAD's error. On 0, *raw is 1 when the ordinary read answers, because the game saved that file
 * without encryption; otherwise *data holds the game's *size bytes, or is NULL when there is no such
 * file. `readdata`: the request is READDATA. */
static uint32_t load_encrypted(const char *dir, const char *name, uint32_t cap, int rw, int readdata,
                               int *raw, const uint8_t **data, uint32_t *size) {
    const uint32_t broken = rw ? ERR_RW_DATA_BROKEN : ERR_LOAD_DATA_BROKEN;
    const uint8_t *entry = save_crypt_entry(name);
    *raw = 0;
    *data = NULL;
    *size = 0;
    if (!entry) {
        if (savedata_member_state(dir, name) == 0) return 0;
        *raw = readdata && save_crypt_list_whole();
        if (*raw) return 0;
        fprintf(stderr, "savedata: LOAD refused: %s is an encrypted save, and its PARAM.SFO %s %s; the save is "
                "left unchanged\n", dir, readdata ? "is damaged and does not list" : "does not list", name);
        sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED_BROKEN));
        return broken;
    }
    switch (save_crypt_read(dir, name, entry, cap, "LOAD", data, size)) {
        case CRYPT_READ_OK: break;
        case CRYPT_READ_NOT_FOUND: return 0;
        case CRYPT_READ_HOST_FAILURE: return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        case CRYPT_READ_TOO_LARGE: return broken;
        default:
            sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED_BROKEN));
            return broken;
    }
    const uint32_t fit = save_data_fit(*data, *size, cap);
    if (fit == SAVE_DOES_NOT_FIT) {
        fprintf(stderr, "savedata: LOAD %s/%s refused: %u bytes exceed the game's %" PRIu32 "-byte buffer\n",
                dir, name, (unsigned)*size, cap);
        return broken;
    }
    *size = fit;
    return 0;
}

/* Whether `dir` holds a file that is neither a system file nor in the open save's list; -1 when it cannot
 * be listed. */
static int save_crypt_unlisted(const char *dir) {
    char **names = NULL;
    size_t count = 0;
    int found = 0;
    if (!savedata_sorted_names(dir, &names, &count)) return -1;
    for (size_t i = 0; i < count; i++)
        if (!is_system_file(names[i]) && !save_crypt_entry(names[i])) found = 1;
    free_names(names, count);
    return found;
}

/* A SAVE over the open save writes the whole save unencrypted: its PARAM.SFO says for every file at once
 * whether the save is encrypted, so a listed file left as it is would reach the game as ciphertext. This
 * lists in s_sd_crypt.others the files the SAVE has to decrypt and write besides its own; `written` is the
 * data file it writes ("" for none) and `listed` the one it lists. 0, with the reason logged and nothing
 * changed, when the save cannot be written whole: then the SAVE is refused. */
static int save_crypt_plan(SavedataDir *d, const char *written, const char *listed) {
    SaveCrypt *c = &s_sd_crypt;
    const char *why = NULL;
    char name[14] = "";
    unsigned names = listed[0] ? 1u : 0u;
    const int unlisted = save_crypt_unlisted(d->dir);
    SdContent held;
    /* The SAVE replaces one PARAM.SFO: another beside it would still mark the save encrypted. */
    if (c->spellings != 1u || !sd_content(d, "PARAM.SFO", &held) || !held.present)
        why = "its PARAM.SFO is there twice, or not in capital letters";
    else if (!c->list)
        why = "its PARAM.SFO has no list of its files";
    else if (unlisted < 0)
        why = "its files cannot be listed";
    else if (unlisted && !save_crypt_list_whole())
        why = "it has a file its list does not name, and its PARAM.SFO is damaged";
    c->other_count = 0;
    for (uint32_t i = 0; !why && i < c->entries; i++) {
        const uint8_t *entry = c->list + i * SAVE_LIST_ENTRY;
        save_list_entry_name(entry, name);
        if (!name[0]) continue;
        const int valid = path_sanitize(name) && !is_system_file(name) && !savedata_is_reserved_name(name);
        const int there = valid ? savedata_member_state(d->dir, name) : 0;
        if (!valid) {
            why = "its list names a file that no game can save";
        } else if (save_crypt_entry(name) != entry) {
            why = "its list names a file twice";
        } else if (there < 0) {
            why = "a file of its list cannot be read, or is not spelled as in the list";
        } else if (!there) {
            fprintf(stderr, "savedata: SAVE %s: its list names %s, which is not there; the file is no "
                    "longer listed\n", d->dir, name);
        } else if (sd_stricmp(name, written) != 0) {
            memcpy(c->others[c->other_count++], name, sizeof(name));
            if (sd_stricmp(name, listed) != 0) names++;
        }
        if (!why) name[0] = '\0';
    }
    if (!why && names > SAVEDATA_SECURE_MAX) why = "its list has no room for one more file";
    if (!why) return 1;
    fprintf(stderr, "savedata: SAVE refused: %s is an encrypted save that cannot be written again without "
            "encryption: %s%s%s%s; the save is left unchanged\n", d->dir, why, name[0] ? " (" : "", name,
            name[0] ? ")" : "");
    sd_toast_encrypted(d->dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED_KEPT));
    return 0;
}

/* The decrypted bytes of save_crypt_plan's file `name`, for its stage; they stay until the next call. */
static int save_crypt_member(const char *dir, const char *name, const uint8_t **data, uint32_t *size) {
    const uint8_t *entry = save_crypt_entry(name);
    const int got = entry ? save_crypt_read(dir, name, entry, NK_SAVECRYPT_FILE_MAX - NK_SAVECRYPT_HEADER, "SAVE",
                                            data, size) : CRYPT_READ_BROKEN;
    if (got == CRYPT_READ_BROKEN || got == CRYPT_READ_TOO_LARGE)
        sd_toast_encrypted(dir, NK_UI_STR(RUNTIME_TOAST_SAVE_ENCRYPTED_KEPT));
    return got == CRYPT_READ_OK;
}

/* Hands a PARAM.SFO sfo_read returned (b, n bytes; NULL when the save has no usable one) back to
 * the game's request. */
static void load_sfo_param(uint32_t param, const uint8_t *b, uint32_t n) {
    if (!b) return;
    /* Every entry in index order, so of two entries with one key the later one is handed back. */
    const uint32_t cnt = sfo_index_count(b);
    for (uint32_t i = 0; i < cnt; i++) {
        const char *key;
        uint16_t fmt;
        const uint8_t *val;
        uint32_t len;
        if (!sfo_index_entry(b, n, i, &key, &fmt, &val, &len)) continue;
        if (fmt == 0x0204 && !strcmp(key, "TITLE"))
            wr_guest_bytes(param + SDP_sfoTitle, val, len, 128);
        else if (fmt == 0x0204 && !strcmp(key, "SAVEDATA_TITLE"))
            wr_guest_bytes(param + SDP_sfoSaveTitle, val, len, 128);
        else if (fmt == 0x0204 && !strcmp(key, "SAVEDATA_DETAIL"))
            wr_guest_bytes(param + SDP_sfoDetail, val, len, 1024);
        else if (fmt == 0x0404 && len >= 4 && !strcmp(key, "PARENTAL_LEVEL")) {
            uint32_t pl; memcpy(&pl, val, 4);
            MEM_W32(param + SDP_sfoParental, pl);
        }
    }
}

/* ---- modes -------------------------------------------------------------------------------- */

static int validate_filedata_readable(uint32_t fd) {
    if (!fd) return 1;
    uint32_t buf = MEM_R32(fd + 0), sz = MEM_R32(fd + 8);
    return sr_guest_span_readable_current(buf, sz);
}

static int validate_filedata_writable(uint32_t fd) {
    if (!fd) return 1;
    uint32_t buf = MEM_R32(fd + 0), cap = MEM_R32(fd + 4);
    return sr_guest_span_writable(buf, cap);
}

/* One member a SAVE writes: its name and the guest (or built) bytes. */
typedef struct {
    const char *name;
    const uint8_t *data;
    uint32_t size;
} SaveMember;

/* A PspUtilitySavedataFileData blob as a member. An absent blob is no member. */
static void save_blob(SaveMember *m, unsigned *n, const char *name, uint32_t fd) {
    uint32_t buf = MEM_R32(fd + 0), sz = MEM_R32(fd + 8);
    if (!buf || !sz) return;
    m[*n].name = name;
    m[*n].data = (const uint8_t *)SR_HOST(buf);
    m[*n].size = sz;
    (*n)++;
}

/* The savedata operation in flight (#1296). A SAVE hands the CPU over between its durable steps
 * (savedata_preempt_point), so another guest thread can run while one operation holds the root
 * lock and an open save directory. That thread may shut the dialog down and start another
 * operation, or end the thread that is saving; neither may reach this one's lock or directory.
 * Written and read only on the runtime thread, like the rest of this file. A suspended owner
 * (sceKernelSuspendThread while parked) keeps the operation in flight, so other savedata calls
 * are refused until it is resumed; on a PSP the utility's own thread would go on saving. */
static struct {
    int active;            /* sr_savedata_execute_sized is running */
    uint32_t owner;        /* its guest thread (sched_current_uid) */
    uint32_t mode;         /* its savedata mode, for the result of an abandoned operation */
    uint32_t size;         /* its parameter block's size, which says whether the block has a key */
    int lock;              /* its savedata_lock result */
    int parked;            /* the owner gave the CPU away at a SAVE point and has not resumed */
    SavedataDir *dir;      /* while parked: the SAVE's open directory */
    uint8_t *sfo;          /* while parked: the SAVE's PARAM.SFO bytes, until they are freed */
    uint64_t stop_deadline_us;   /* a stop waits for a parked SAVE until then; 0 = no stop yet */
    int stop_expired_said;       /* the window's expiry has been reported */
} s_sd_flight;

/* The preemption timer's edge inside a SAVE (#1296). A SAVE makes one durable host write per
 * member, then journals, publishes, commits and cleans up, each step about 2 ms on an SSD: a Hot
 * Shots Tennis save ran its caller for 32 ms in one call while the game's priority-16 sound
 * threads were due. Between those steps the call hands the CPU over (sched_preempt_point), as a
 * GE list does between commands; only a strictly stronger thread runs. As on the PSP, where a
 * utility thread does this work, the caller's threads keep running meanwhile; another savedata
 * operation is refused until this one ends (sr_savedata_execute_sized), and the save directory
 * stays locked against other processes. Once the run is stopping the SAVE keeps the CPU and
 * finishes. */
static void savedata_preempt_point(SavedataDir *d, uint8_t *sfo) {
    if (!atomic_load_explicit(&sr_preempt_due, memory_order_relaxed)) return;
    if (sr_sched_stop_requested && sr_sched_stop_requested()) return;
    s_sd_flight.dir = d;
    s_sd_flight.sfo = sfo;
    s_sd_flight.parked = 1;
    sched_preempt_point();
    s_sd_flight.parked = 0;
    s_sd_flight.dir = NULL;
    s_sd_flight.sfo = NULL;
    s_sd_flight.stop_deadline_us = 0;
    s_sd_flight.stop_expired_said = 0;
}

/* A guest thread ends, or the guest world is retired, while its SAVE is parked: its host
 * coroutine is destroyed and the SAVE never resumes (sr_hle_release_thread_resources). Close
 * what the SAVE holds so the next operation takes the lock afresh. Whatever the SAVE had
 * already written stays on disk; the next savedata call on that save recovers it from the
 * journal, rolling it back or finishing it, as after a crash. Only the owner's parked SAVE is
 * released: another thread's end, or the owner's while its operation runs, changes nothing.
 * Returns the abandoned operation's result, its mode's access error (UNMEASURED, like every
 * savedata_access_error code), for the dialog whose Update never returns (hle.c); 0 when
 * nothing was released. */
static uint32_t savedata_access_error(uint32_t mode);
uint32_t sr_savedata_release_thread(uint32_t thread_uid) {
    if (!s_sd_flight.active || !s_sd_flight.parked || s_sd_flight.owner != thread_uid) return 0;
    fprintf(stderr, "savedata: guest thread 0x%" PRIx32 " ended inside a SAVE; the next savedata "
            "call recovers that save from its journal\n", thread_uid);
    const uint32_t result = savedata_access_error(s_sd_flight.mode);
    if (s_sd_flight.dir) sd_dir_close(s_sd_flight.dir);
    free(s_sd_flight.sfo);
    save_crypt_close();
    savedata_unlock(s_sd_flight.lock);
    memset(&s_sd_flight, 0, sizeof(s_sd_flight));
    return result;
}

/* The driver's stop check (#1296): a stop that comes while a SAVE is parked waits for the SAVE
 * to resume and finish (it does not hand the CPU over again once a stop is due), so the stop
 * still lands between savedata calls. SR_SAVEDATA_STOP_WINDOW_US of guest time bounds the
 * wait, for a guest whose stronger threads never let the saving thread run again; a stop past
 * it leaves the SAVE parked, half done, to the journal. The window is a host policy, like the
 * quit window (SR_EXIT_REQUEST_WINDOW_US in hle.c), and has the same length. The hold and its
 * expiry each print one line. Returns 1 while the stop should wait. */
#define SR_SAVEDATA_STOP_WINDOW_US 5000000u
int sr_savedata_stop_deferred(uint64_t now_us) {
    if (!s_sd_flight.parked) return 0;
    if (!s_sd_flight.stop_deadline_us) {
        s_sd_flight.stop_deadline_us = now_us + SR_SAVEDATA_STOP_WINDOW_US;
        fprintf(stderr, "savedata: the stop waits for a SAVE parked at a preemption point, up to "
                "%u us of guest time\n", SR_SAVEDATA_STOP_WINDOW_US);
    }
    if (now_us < s_sd_flight.stop_deadline_us) return 1;
    if (!s_sd_flight.stop_expired_said) {
        s_sd_flight.stop_expired_said = 1;
        fprintf(stderr, "savedata: the stop window passed with the SAVE still parked; the run "
                "stops, and the next savedata call recovers that save from its journal\n");
    }
    return 0;
}

/* SAVE (and AUTOSAVE, LISTSAVE, MAKEDATA, WRITEDATA): one transaction over the members (see
 * "the SAVE transaction"). keep_previous: an automatically confirmed list overwrite keeps the
 * version it replaces under R names (resolve_save). */
static uint32_t do_save(uint32_t param, const char *game, const char *save, int keep_previous) {
    char dir[PATH_MAX], fileName[16], title[128], saveTitle[128], detail[1024], saveDir[64];
    rd_cstr(param + SDP_fileName, fileName, SDP_FILENAME_CAP);
    uint32_t dataBuf = MEM_R32(param + SDP_dataBuf);
    uint32_t dataSize = MEM_R32(param + SDP_dataSize);

    /* Atomic preflight: validate guest buffers and the guest-chosen filename
     * before any host directory creation or file write. */
    if (fileName[0] && !path_sanitize(fileName)) return 0x80110381u;
    if (fileName[0] && dataSize) {
        if (!dataBuf || dataSize >= 0x04000000u ||
            !sr_guest_span_readable_current(dataBuf, dataSize))
            return 0x80110381u;
    }
    if (!validate_filedata_readable(param + SDP_icon0) ||
        !validate_filedata_readable(param + SDP_icon1) ||
        !validate_filedata_readable(param + SDP_pic1) ||
        !validate_filedata_readable(param + SDP_snd0)) {
        return 0x80110381u;
    }
    /* A data file named like a system member or a bookkeeping file would be replaced by that
     * member in the same SAVE, so the game's bytes would be lost while the SAVE succeeded. */
    if (fileName[0] && (is_system_file(fileName) || savedata_is_reserved_name(fileName))) {
        fprintf(stderr, "savedata: SAVE refused: the data file name '%s' is reserved for the "
                "save's own files\n", fileName);
        return ERR_SAVE_PARAM_UNMEASURED;
    }
    if (!save_dir(dir, sizeof(dir), game, save)) {
        nk_guest_log("savedata: SAVE refused: '%s%s' cannot name a save directory\n", game, save);
        return ERR_SAVE_PARAM_UNMEASURED;
    }

    const int existed = dir_exists(dir);
    if (!s_storage.prepare(dir)) {
        /* A full volume can refuse even the save's folder: the game is told it is full (#5615). */
        if (io_memstick_card_admits(0u, 1u, NULL, NULL) != 0) return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
        fprintf(stderr, "savedata: MEMSTICK_FULL: the card has no room for the save folder %s\n", dir);
        return ERR_SAVE_NOSPACE_UNMEASURED;
    }
    SavedataDir d;
    if (!sd_dir_open(&d, dir)) return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
    if (sd_recover(&d, 1) == SD_RECOVER_FAILED) {
        sd_dir_close(&d);
        return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
    }
    /* Over an encrypted save this SAVE writes every file of it, unencrypted, and keeps the encrypted
     * ones under R names: they may be the only copy of a save the player brought from a PSP. */
    const int crypt = save_crypt_open(dir, "SAVE", param, s_sd_flight.size);
    if (crypt != SD_CRYPT_PLAIN &&
        (crypt != SD_CRYPT_READABLE || !save_crypt_plan(&d, dataBuf && dataSize ? fileName : "", fileName))) {
        sd_dir_close(&d);
        return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
    }
    if (crypt == SD_CRYPT_READABLE) keep_previous = 1;

    SaveMember mem[SAVEDATA_STAGE_MAX];
    unsigned n = 0;
    uint32_t sfo_size = 0;
    rd_cstr(param + SDP_sfoTitle, title, sizeof(title));
    rd_cstr(param + SDP_sfoSaveTitle, saveTitle, sizeof(saveTitle));
    rd_cstr(param + SDP_sfoDetail, detail, sizeof(detail));
    snprintf(saveDir, sizeof(saveDir), "%s%s", game, save);
    uint8_t *sfo = sfo_build(title, saveTitle, detail, saveDir, MEM_R8(param + SDP_sfoParental),
                             fileName, s_sd_crypt.others, s_sd_crypt.other_count, &sfo_size);
    if (!sfo) {
        sd_dir_close(&d);
        return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
    }
    if (fileName[0] && dataBuf && dataSize) {
        mem[n].name = fileName;
        mem[n].data = (const uint8_t *)SR_HOST(dataBuf);
        mem[n].size = dataSize;
        n++;
    }
    mem[n].name = "PARAM.SFO";
    mem[n].data = sfo;
    mem[n].size = sfo_size;
    n++;
    save_blob(mem, &n, "ICON0.PNG", param + SDP_icon0);
    save_blob(mem, &n, "ICON1.PMF", param + SDP_icon1);
    save_blob(mem, &n, "PIC1.PNG", param + SDP_pic1);
    save_blob(mem, &n, "SND0.AT3", param + SDP_snd0);
    for (unsigned i = 0; i < s_sd_crypt.other_count; i++, n++) {
        mem[n].name = s_sd_crypt.others[i];
        mem[n].data = NULL;                     /* decrypted when it is staged */
        mem[n].size = 0;
    }

    SdRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.n = n;
    rec.flags = keep_previous ? SD_RECORD_FLAG_KEEP_PREVIOUS : 0u;
    const int64_t when = savedata_stamp_unix_seconds();
    int nospace = 0, committed = 0, ok = 1;
    char sn[40], pn[40];
    /* 2. Stage every member. */
    for (unsigned i = 0; ok && i < n; i++) {
        savedata_preempt_point(&d, sfo);
        ok = (mem[i].data || save_crypt_member(dir, mem[i].name, &mem[i].data, &mem[i].size)) &&
             stage_name(sn, sizeof(sn), i) &&
             sd_write_new(&d, sn, mem[i].data, mem[i].size, when, &nospace);
        if (!ok) break;
        rec.s[i].new_size = mem[i].size;
        rec.s[i].new_hash = sd_fnv1a64(SD_FNV_OFFSET, mem[i].data, mem[i].size);
    }
    free(sfo);
    /* 3. What each member holds now. Only "no such file" counts as absent. */
    for (unsigned i = 0; ok && i < n; i++) {
        SdContent c;
        ok = sd_content(&d, mem[i].name, &c);
        snprintf(rec.s[i].name, sizeof(rec.s[i].name), "%s", ok && c.present ? c.disk_name : mem[i].name);
        rec.s[i].prev = (uint8_t)(ok && c.present);
        rec.s[i].old_size = c.size;
        rec.s[i].old_hash = c.hash;
        if (!ok) fprintf(stderr, "savedata: SAVE %s: %s is not a readable regular file\n", dir, mem[i].name);
    }
    /* 4-6. Journal, publish, commit. */
    if (ok) {
        savedata_preempt_point(&d, NULL);
        uint8_t b[SD_RECORD_MAX];
        const uint32_t len = sd_record_encode(&rec, b);
        ok = sd_write_new(&d, SAVEDATA_JOURNAL_NAME, b, len, when, &nospace) && sd_metadata_checkpoint(&d);
    }
    for (unsigned i = 0; ok && i < n; i++) {
        savedata_preempt_point(&d, NULL);
        ok = stage_name(sn, sizeof(sn), i) && prev_name(pn, sizeof(pn), rec.s[i].name) &&
             (!rec.s[i].prev || sd_rename(&d, rec.s[i].name, pn, 0)) &&
             sd_rename(&d, sn, rec.s[i].name, 0);
    }
    savedata_preempt_point(&d, NULL);
    if (ok) ok = sd_metadata_checkpoint(&d);
    if (ok) committed = sd_rename(&d, SAVEDATA_JOURNAL_NAME, SAVEDATA_COMMIT_NAME, 0);
    if (committed && !sd_metadata_checkpoint(&d))
        fprintf(stderr, "savedata: SAVE %s committed, but the host could not confirm it is on disk\n", dir);
    /* 7. Clean up, or undo, from what is on disk. */
    savedata_preempt_point(&d, NULL);
    const int r = sd_recover(&d, 0);
    sd_dir_close(&d);
    if (committed || r == SD_RECOVER_COMMITTED) {
        if (!committed)
            fprintf(stderr, "savedata: SAVE %s: the commit was reported as failed but took effect\n", dir);
        if (sdlog()) fprintf(stderr, "savedata: SAVE %s/%s (%" PRIu32 " bytes)\n", dir, fileName, dataSize);
        if (crypt == SD_CRYPT_READABLE) {
            fprintf(stderr, "savedata: SAVE %s: the encrypted save is now written without encryption, %u other "
                    "file(s) of it included; its encrypted files are kept\n", dir, s_sd_crypt.other_count);
            sd_toast_converted(dir);
        }
        return 0;
    }
    if (!existed) {
        /* A first SAVE that failed leaves no empty directory that LIST would show as a save. */
        char rel[SR_CD_REL_MAX];
        sr_cd_root root;
        if (save_rel(rel, sizeof(rel), game, save) && sr_cd_root_open(ms_root(), &root) == SR_CD_OK) {
            (void)sr_cd_remove_dir_empty(&root, rel);
            sr_cd_root_close(&root);
        }
    }
    fprintf(stderr, "savedata: SAVE %s failed (%s); the previous save is kept\n", dir,
            nospace ? "the volume is full" : r == SD_RECOVER_FAILED ? "recovery is incomplete"
                                                                    : "a host operation failed");
    return nospace ? ERR_SAVE_NOSPACE_UNMEASURED : ERR_SAVE_ACCESS_ERROR_UNMEASURED;
}

static int dir_exists(const char *dir) {
#ifdef _WIN32
    /* A directory that resolves outside the memory-stick root (a junction, a
     * device alias) does not exist as far as savedata is concerned. */
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!ms_canonical_root(canonical_root, sizeof(canonical_root)/sizeof(wchar_t)))
        return 0;
    if (!sr_vfs_dir_is_contained(dir, canonical_root)) return 0;
    return sd_host_is_dir(dir);
#else
#if (defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS))
    char rel[SR_CD_REL_MAX];
    if (!savedata_root_relative(dir, rel, sizeof(rel))) return 0;
    sr_cd_root root;
    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;
    sr_cd_status st = sr_cd_dir_is_contained(&root, rel);
    sr_cd_root_close(&root);
    return st == SR_CD_OK;
#else
    return 0;
#endif
#endif
}

/* 1 for a contained directory, 0 for a missing name, -1 for an unknown state.
 * Directory listings can omit a confirmed regular file or a rejected link. Use the
 * same lookup of the name itself so a retry cannot hide a lookup error. */
static int save_dir_lookup(const char *dir, int list_entry) {
    if (dir_exists(dir)) return 1;
#ifdef _WIN32
    wchar_t *wpath = sr_vfs_utf8_to_wide_slashes(dir, NULL);
    if (!wpath) return -1;
    const DWORD attrs = GetFileAttributesW(wpath);
    const DWORD err = attrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
    free(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? 0 : -1;
    if (list_entry && ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) ||
                       !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)))) return 0;
#else
    struct stat st;
    char spelled[PATH_MAX];
    if (lstat(dir, &st) != 0 &&
        !(sd_host_respell(dir, spelled, sizeof(spelled)) && lstat(spelled, &st) == 0))
        return errno == ENOENT ? 0 : -1;
    if (list_entry && (S_ISLNK(st.st_mode) || S_ISREG(st.st_mode))) return 0;
#endif
    return -1;
}

/* For a named save or the save root, an occupied path is never absent. */
static int save_dir_state(const char *dir) {
    return save_dir_lookup(dir, 0);
}

/* Read a host file into a guest PspUtilitySavedataFileData block {buf, bufSize, size, unk}.
 * PPSSPP loads ICON0/ICON1/PIC1/SND0 back on every Load; some games require it. */
static void load_filedata(const char *dir, const char *name, uint32_t fd) {
    uint32_t buf = MEM_R32(fd + 0), cap = MEM_R32(fd + 4);
    if (!buf || !cap) return;
    if (!sr_guest_span_writable(buf, cap)) return;
    uint32_t rd = 0;
    sr_guest_vram_write_prepare_bytes(buf, cap);
    int loaded = s_storage.read(dir, name, (uint8_t *)SR_HOST(buf), cap, &rd);
    sr_guest_vram_write_commit_bytes(buf, rd);
    if (loaded) {
        MEM_W32(fd + 8, rd);
    }
}

/* rw: READDATA or READDATASECURE, whose damaged-save code is the RW family's. */
static uint32_t do_load(uint32_t param, const char *game, const char *save, int rw) {
    char dir[PATH_MAX], fileName[16];
    rd_cstr(param + SDP_fileName, fileName, SDP_FILENAME_CAP);
    uint32_t dataBuf = MEM_R32(param + SDP_dataBuf);
    uint32_t cap = MEM_R32(param + SDP_dataBufSize);

    /* Atomic preflight: validate output buffers and the guest-chosen filename
     * before mutating guest SDP_dataSize or guest registers. */
    if (fileName[0] && !path_sanitize(fileName)) return ERR_LOAD_NOT_FOUND;
    if (fileName[0] && (dataBuf || cap)) {
        if (!dataBuf || cap == 0 || cap >= 0x04000000u || !sr_guest_span_writable(dataBuf, cap))
            return ERR_LOAD_NO_DATA;
    }
    if (!validate_filedata_writable(param + SDP_icon0) ||
        !validate_filedata_writable(param + SDP_icon1) ||
        !validate_filedata_writable(param + SDP_pic1) ||
        !validate_filedata_writable(param + SDP_snd0)) {
        return ERR_LOAD_NO_DATA;
    }

    if (!save_dir(dir, sizeof(dir), game, save)) return ERR_LOAD_NO_DATA;
    const int state = save_dir_state(dir);
    if (state == 0) {
        if (sdlog()) nk_guest_log("savedata: LOAD %s%s -> no data\n", game, save);
        return ERR_LOAD_NO_DATA;
    }
    if (state < 0) {
        const uint32_t mode = MEM_R32(param + SDP_mode);
        const char *name = mode == SD_AUTOLOAD ? "AUTOLOAD" : mode == SD_LISTLOAD ? "LISTLOAD"
                         : mode == SD_READDATA ? "READDATA" : mode == SD_READDATASECURE
                           ? "READDATASECURE" : "LOAD";
        nk_guest_log("savedata: LOAD %s PSP/SAVEDATA/%s%s lookup failed; "
                "the save is left exactly as it is\n", name, game, save);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    /* An unfinished SAVE is settled before anything is read: no read ever sees half of one. */
    if (!savedata_recover(dir)) return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    int raw = 1;                    /* the file's own bytes are the game's data */
    const uint8_t *opened = NULL;   /* otherwise: an encrypted file's data, NULL when it is missing */
    uint32_t opened_size = 0;
    if (fileName[0]) {
        /* A host that is out of memory, or cannot open the file, is an access error, never a
         * damaged save (#4163, #5893). */
        const int crypt = save_crypt_open(dir, "LOAD", param, s_sd_flight.size);
        if (crypt == SD_CRYPT_HOST_FAILURE) return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        if (crypt == SD_CRYPT_REFUSED) return ERR_LOAD_DATA_BROKEN_UNMEASURED;
        if (crypt == SD_CRYPT_READABLE && dataBuf) {
            const uint32_t refused = load_encrypted(dir, fileName, cap, rw, s_sd_flight.mode == SD_READDATA,
                                                    &raw, &opened, &opened_size);
            if (refused) return refused;
        }
    }
    /* No PARAM.SFO: a damaged save, whether or not the data file is there (PSP, loadbroken),
     * and dataSize is left as the game wrote it (PSP-HLE-SAVEDATA-NODATA-001, CAPTURED on a
     * PSP-3000: AUTOLOAD, READDATA and READDATASECURE left it at its preset; LOAD and LISTLOAD
     * are UNMEASURED and follow AUTOLOAD). */
    if (savedata_member_state(dir, "PARAM.SFO") == 0)
        return rw ? ERR_RW_DATA_BROKEN : ERR_LOAD_DATA_BROKEN;
    /* The strings handed back below are read before anything is written to the request, so a
     * host that cannot allocate the memory for them, or cannot open the file, fails the load as
     * its access error and changes nothing, rather than succeeding with the save's title missing
     * (#4163, #5893). */
    uint8_t *sfo = NULL;
    uint32_t sfo_n = 0;
    if (!sfo_read(dir, &sfo, &sfo_n)) {
        fprintf(stderr, "savedata: LOAD failed: the host could not read %s/PARAM.SFO; "
                "the save is left exactly as it is\n", dir);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    /* dataSize is zeroed before the read, as PPSSPP's LoadSaveData does; what a PSP leaves
     * there when the read then fails is UNMEASURED. */
    MEM_W32(param + SDP_dataSize, 0);
    /* Blank fileName means success without reading data (PPSSPP LoadSaveData); the SFO and
     * icon blobs are still handed back. */
    if (fileName[0]) {
        uint32_t rd = 0;
        int got;
        if (!dataBuf) {
            /* No buffer: the data file must exist, and none of it is read. */
            got = host_read_exact(dir, fileName, NULL, 0u, &rd);
            if (got == HOST_READ_TOO_LARGE) got = HOST_READ_OK;
            rd = 0;
        } else if (!raw) {
            got = opened ? HOST_READ_OK : HOST_READ_NOT_FOUND;
            rd = opened_size;
            if (opened) {
                sr_guest_vram_write_prepare_bytes(dataBuf, rd);
                memcpy(SR_HOST(dataBuf), opened, rd);
                sr_guest_vram_write_commit_bytes(dataBuf, rd);
            }
        } else {
            /* Issue #1387: one open measures and reads the file, so data that does not fit the
             * guest buffer is refused, not cut to the buffer size and reported as a success,
             * and a file replaced between a size probe and the read cannot come back short.
             * The code follows PPSSPP; the one a PSP returns here is UNMEASURED. */
            sr_guest_vram_write_prepare_bytes(dataBuf, cap);
            got = host_read_exact(dir, fileName, (uint8_t *)SR_HOST(dataBuf), cap, &rd);
            sr_guest_vram_write_commit_bytes(dataBuf, got == HOST_READ_OK ? rd : 0u);
            if (got == HOST_READ_TOO_LARGE && rd - cap < NK_SAVECRYPT_BLOCK) got = load_padded(dir, fileName, dataBuf, cap, &rd);
        }
        if (got != HOST_READ_OK) {
            free(sfo);
            if (got == HOST_READ_NOT_FOUND) {
                if (sdlog()) fprintf(stderr, "savedata: LOAD %s -> file not found\n", dir);
                return ERR_LOAD_NOT_FOUND;
            }
            if (got == HOST_READ_TOO_LARGE) {
                fprintf(stderr, "savedata: LOAD %s/%s refused: %u bytes exceed the game's %" PRIu32
                        "-byte buffer\n", dir, fileName, (unsigned)rd, cap);
                return ERR_LOAD_DATA_BROKEN_UNMEASURED;
            }
            /* The file is there, so the game must not hear that it is missing: it may then offer to
             * start over (#5893). One the host cannot open or read is an access error, as a save
             * directory it cannot read is; one that came back short is a damaged save. What a PSP
             * returns in either case is UNMEASURED. */
            if (got == HOST_READ_NO_ACCESS) {
                fprintf(stderr, "savedata: LOAD failed: %s/%s is there, but the host cannot open or "
                        "read it; the save is left exactly as it is\n", dir, fileName);
                return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
            }
            fprintf(stderr, "savedata: LOAD failed: %s/%s could not be read in full\n", dir, fileName);
            return ERR_LOAD_DATA_BROKEN_UNMEASURED;
        }
        MEM_W32(param + SDP_dataSize, rd);
        if (sdlog()) {
            const uint8_t *p = dataBuf ? (const uint8_t *)SR_HOST(dataBuf) : NULL;
            uint8_t b0 = (p && rd > 0) ? p[0] : 0;
            uint8_t b1 = (p && rd > 1) ? p[1] : 0;
            uint8_t b2 = (p && rd > 2) ? p[2] : 0;
            uint8_t b3 = (p && rd > 3) ? p[3] : 0;
            fprintf(stderr, "savedata: LOAD %s (%u bytes) -> buf=0x%08" PRIx32 " cap=%" PRIu32 " first=%02x%02x%02x%02x\n",
                    dir, (unsigned)rd, dataBuf, cap, b0, b1, b2, b3);
        }
    } else if (sdlog()) {
        fprintf(stderr, "savedata: LOAD %s (blank fileName: SFO/icons only)\n", dir);
    }
    /* copy the resolved save dir name back into the request (PPSSPP) */
    wr_fixed(param + SDP_saveName, save, 20);
    load_sfo_param(param, sfo, sfo_n);     /* hand TITLE/SAVEDATA_TITLE/... back (LoadSFO) */
    free(sfo);
    load_filedata(dir, "ICON0.PNG", param + SDP_icon0);
    load_filedata(dir, "ICON1.PMF", param + SDP_icon1);
    load_filedata(dir, "PIC1.PNG", param + SDP_pic1);
    load_filedata(dir, "SND0.AT3", param + SDP_snd0);
    MEM_W32(param + SDP_bind, 1021);       /* PSP always responds this; unlocks some games */
    return 0;
}

/* DELETE family: remove one save directory and everything in it.
 *
 * Both destructive savedata paths now speak the host-neutral contained-delete
 * contract (vfs_contained.h) instead of a host primitive. No absolute pathname
 * is re-resolved here, and no host that lacks a containment backend gets an
 * unsafe by-name fallback -- it gets SR_CD_UNSUPPORTED_HOST and deletes
 * nothing. See vfs_contained.h for the per-backend anchoring proofs. */
static uint32_t do_delete(const char *game, const char *save) {
    sr_savestate_user_write("savedata-delete");
    io_memstick_changed();
    char rel[SR_CD_REL_MAX], dir[PATH_MAX];
    if (!save_rel(rel, sizeof(rel), game, save) || !save_dir(dir, sizeof(dir), game, save))
        return ERR_DELETE_NO_DATA;
    /* No save: nothing to delete. AUTODELETE returns DELETE_NO_DATA and DELETEDATA RW_NO_DATA
     * there (PSP-HLE-SAVEDATA-NODATA-001, CAPTURED on a PSP-3000); what DELETE (mode 10)
     * returns is UNMEASURED and follows AUTODELETE. A directory without PARAM.SFO is deleted
     * like any other (PSP, deletebroken: result 0). Anything at that name that is not known to
     * be a directory is refused, and nothing is deleted. */
    const int state = save_dir_state(dir);
    if (state == 0) return ERR_DELETE_NO_DATA;
    if (state < 0) return ERR_DELETE_ACCESS_ERROR_UNMEASURED;
    /* An unfinished SAVE is settled first, and a save this runtime cannot read is kept. */
    if (!savedata_recover(dir) || savedata_encrypted(dir, "DELETE"))
        return ERR_DELETE_ACCESS_ERROR_UNMEASURED;
    sr_cd_root root;
    sr_cd_status st = sr_cd_root_open(ms_root(), &root);
    if (st == SR_CD_OK) {
        st = sr_cd_delete_dir_shallow(&root, rel);
        sr_cd_root_close(&root);
    }
    if (st == SR_CD_OK) {
        if (sdlog())
            fprintf(stderr, "savedata: DELETE %s [%s] -> ok\n", rel, sr_cd_backend_name());
        return 0;
    }
    /* The save was there a moment ago: a deletion that fails (a folder or a file the host keeps,
     * a removal cut short) leaves it, or part of it, on disk, so it is an access error, never
     * "no save data". Only a save that is gone by now reports DELETE_NO_DATA. */
    fprintf(stderr, "savedata: DELETE %s [%s] failed (%s); what remains of the save is kept\n",
            rel, sr_cd_backend_name(), sr_cd_status_name(st));
    return st == SR_CD_NOT_FOUND ? ERR_DELETE_NO_DATA : ERR_DELETE_ACCESS_ERROR_UNMEASURED;
}

/* ERASE/ERASESECURE: remove just the named data file inside the save dir (PPSSPP DeleteData). */
static uint32_t do_erase(uint32_t param, const char *game, const char *save) {
    sr_savestate_user_write("savedata-erase");
    io_memstick_changed();
    char rel[SR_CD_REL_MAX], dir[PATH_MAX], fileName[16];
    rd_cstr(param + SDP_fileName, fileName, SDP_FILENAME_CAP);
    if (fileName[0] && (!path_sanitize(fileName) || savedata_is_reserved_name(fileName)))
        return ERR_RW_NO_DATA;
    if (!save_rel(rel, sizeof(rel), game, save) || !save_dir(dir, sizeof(dir), game, save))
        return ERR_RW_NO_DATA;
    /* No save: RW_NO_DATA for ERASE and ERASESECURE (PSP-HLE-SAVEDATA-NODATA-001, CAPTURED on a
     * PSP-3000). Anything at that name that is not known to be a directory is refused, and
     * nothing is erased. */
    const int state = save_dir_state(dir);
    if (state == 0) return ERR_RW_NO_DATA;
    if (state < 0) return ERR_RW_NO_MEMSTICK_UNMEASURED;
    /* No file name: 0 for a save that exists, and nothing is deleted (pspautotests
     * tests/utility/savedata/deleteemptyfilename.expected, revision bf18b62c, recorded on a PSP).
     * That save was made with a key and secureVersion 0, which a PSP encrypts
     * (secureversion.expected, revision ae2a89c4), so an encrypted save answers the same.
     * UNMEASURED: a save whose PARAM.SFO is missing or cannot be read; it stays RW_NO_DATA. */
    if (!fileName[0]) {
        uint8_t mode = 0;
        if (!savedata_recover(dir)) return ERR_RW_NO_MEMSTICK_UNMEASURED;
        return savedata_member_state(dir, "PARAM.SFO") == 1 && savedata_crypt_mode(dir, &mode) > 0
                   ? 0u : ERR_RW_NO_DATA;
    }
    /* ERASE removes one member, so the directory must be fully settled first: no record or
     * previous copy may still name the file it is about to delete. */
    if (!savedata_recover_settled(dir) || savedata_encrypted(dir, "ERASE"))
        return ERR_RW_NO_MEMSTICK_UNMEASURED;
    /* No PARAM.SFO: a damaged save, and nothing in it is erased (PSP, deletebroken). */
    if (savedata_member_state(dir, "PARAM.SFO") == 0) return ERR_RW_DATA_BROKEN;
    /* A data file that is not there is RW_FILE_NOT_FOUND (PSP, deletebroken). It is looked up
     * before the deletion, because on Windows the deletion primitive reports a missing file as
     * one it refuses. */
    if (savedata_member_state(dir, fileName) == 0) return ERR_RW_NOT_FOUND;
    sr_cd_root root;
    sr_cd_status st = sr_cd_root_open(ms_root(), &root);
    if (st == SR_CD_OK) {
        /* A directory entry fails closed with SR_CD_IS_DIRECTORY: ERASE names a
         * file, and the backend proves that through the deletion primitive
         * itself rather than through a by-name type probe. */
        st = sr_cd_delete_leaf(&root, rel, fileName);
        sr_cd_root_close(&root);
    }
    if (st == SR_CD_OK) {
        if (sdlog())
            fprintf(stderr, "savedata: ERASE %s/%s [%s] -> ok\n", rel, fileName,
                    sr_cd_backend_name());
        return 0;
    }
    /* The file was there a moment ago: a deletion the host refuses keeps it, so the result is an
     * access error (this family has none; the Memory Stick reads as unavailable), never "no
     * save data". Only a file that is gone by now reports RW_NO_DATA. */
    fprintf(stderr, "savedata: ERASE %s/%s [%s] failed (%s); the file is kept\n", rel, fileName,
            sr_cd_backend_name(), sr_cd_status_name(st));
    return st == SR_CD_NOT_FOUND ? ERR_RW_NO_DATA : ERR_RW_NO_MEMSTICK_UNMEASURED;
}

/* LIST (11): fill idList with this game's save directories. */
/* Fields added by later parameter versions are absent from an older block, even
 * when the guest memory after it is mapped: an absent optional pointer reads as null. */
static uint32_t savedata_optional_pointer(uint32_t param, uint32_t size, uint32_t offset) {
    return offset <= size && size - offset >= 4u ? MEM_R32(param + offset) : 0u;
}

/* `count` entries of `bytes` each at `base`, all writable guest memory (checked arithmetic).
 * Nested output blocks are checked before the first byte of a result is written (#1386), and
 * only for what will be written: a count larger than the game's buffer holds is not a reason to
 * refuse while it asks for fewer. */
static int savedata_entries_writable(uint32_t base, uint32_t count, uint32_t bytes) {
    uint32_t span = 0;
    if (!count) return 1;
    return base && sr_size_mul_ok(count, bytes, &span) && sr_guest_span_writable(base, span);
}

#define SAVEDATA_IDLIST_BYTES   12u     /* SceUtilitySavedataIdListInfo: max, result, entries */
#define SAVEDATA_IDLIST_ENTRY   72u     /* SceUtilitySavedataIdListEntry */
#define SAVEDATA_FILELIST_BYTES 36u     /* SceUtilitySavedataFileListInfo */
#define SAVEDATA_FILELIST_ENTRY 80u     /* SceUtilitySavedataFileListEntry */

static uint32_t do_list(uint32_t param, uint32_t size, const char *game) {
    uint32_t idList = savedata_optional_pointer(param, size, SDP_idList);
    if (!idList) return 0;
    if (!sr_guest_span_readable(idList, SAVEDATA_IDLIST_BYTES) ||
        !sr_guest_span_writable(idList, SAVEDATA_IDLIST_BYTES)) {
        fprintf(stderr, "savedata: LIST refused: idList 0x%08" PRIx32 " is not a writable "
                "12-byte block\n", idList);
        return ERR_RW_BAD_PARAMS_UNMEASURED;
    }
    uint32_t maxCount = MEM_R32(idList + 0);
    uint32_t entries = MEM_R32(idList + 8);
    char root[PATH_MAX], path[PATH_MAX];
    if (!savedata_root(root, sizeof(root))) return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
#ifdef _WIN32
    wchar_t canonical_root[SR_VFS_WIDE_CAP];
    if (!ms_canonical_root(canonical_root, sizeof(canonical_root)/sizeof(wchar_t)) ||
        !sd_host_is_dir(ms_root())) {
        fprintf(stderr, "savedata: LIST refused: could not resolve the Memory Stick folder\n");
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    if (!sr_vfs_dir_is_contained(root, canonical_root)) {
        /* Windows also reports PATH_NOT_FOUND below a regular file. Only a
         * missing PSP directory or a missing child of a real PSP directory
         * means there are no saves. */
        char psp[PATH_MAX];
        if (!path_join(psp, sizeof(psp), ms_root(), "PSP") ||
            save_dir_state(psp) < 0 || save_dir_state(root) != 0) {
            fprintf(stderr, "savedata: LIST refused: could not resolve the save folder\n");
            return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        }
        MEM_W32(idList + 4, 0);
        return 0;
    }
#endif
    /* Enumerate first, then check the output span for exactly the rows that will be written,
     * then write: a refused request leaves the game's buffers untouched. */
    char **names = NULL;
    size_t name_count = 0;
    uint32_t found = 0;
    const char **rows = NULL;
    int64_t *times = NULL;
    size_t gl = strlen(game);
    /* No PSP/SAVEDATA is no save at all. One that is there, or may be, but cannot be listed in
     * full is an access error, never a shorter list (#3408); the game's buffers are untouched. */
    if (gl && !savedata_sorted_names(root, &names, &name_count) && save_dir_state(root) != 0) {
        fprintf(stderr, "savedata: LIST refused: the save folder %s could not be listed in full\n",
                root);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    if (name_count) {
        rows = (const char **)calloc(name_count, sizeof(*rows));
        times = (int64_t *)calloc(name_count, sizeof(*times));
        if (!rows || !times) {
            free(rows); free(times); free_names(names, name_count);
            return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        }
    }
    for (size_t i = 0; i < name_count; i++) {
        const char *name = names[i];
        if (strncmp(name, game, gl) != 0 || name[0] == '.') continue;
        /* A directory name is guest-influenced data at rest; the same
         * component rules apply before anything is opened or listed. */
        if (!path_sanitize(name)) continue;
        if (!path_join(path, sizeof(path), root, name)) continue;
        /* A plain file or a rejected link is no save. An unknown entry may be
         * one, so refuse the entire list before writing any guest output. */
        const int state = save_dir_lookup(path, 1);
        if (state < 0) {
            fprintf(stderr, "savedata: LIST refused: PSP/SAVEDATA/%s lookup failed; the list is "
                    "not reported without it\n", name);
            free(rows); free(times); free_names(names, name_count);
            return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        }
        if (!state) continue;
        (void)savedata_recover(path);     /* settle an unfinished SAVE before its time is read */
        rows[found] = name;
        times[found] = savedata_save_time(path);
        found++;
    }
    uint32_t written = found < maxCount ? found : maxCount;
    if (written && !savedata_entries_writable(entries, written, SAVEDATA_IDLIST_ENTRY)) {
        fprintf(stderr, "savedata: LIST refused: %" PRIu32 " entries at 0x%08" PRIx32
                " are not writable\n", written, entries);
        free(rows); free(times); free_names(names, name_count);
        return ERR_RW_BAD_PARAMS_UNMEASURED;
    }
    for (uint32_t i = 0; i < written; i++) {
        uint32_t e = entries + i * SAVEDATA_IDLIST_ENTRY;
        MEM_W32(e + 0, 0x11FF);                       /* st_mode (directory) */
        put_psp_times(e + 4, times[i]);
        wr_fixed(e + 52, rows[i] + gl, 20);           /* saveName part only */
    }
    free(rows); free(times); free_names(names, name_count);
    MEM_W32(idList + 4, written);                      /* resultCount */
    if (sdlog()) fprintf(stderr, "savedata: LIST %s* -> %" PRIu32 " saves\n", game, written);
    return 0;
}

static int is_system_file(const char *n) {
    return !sd_stricmp(n, "PARAM.SFO") || !sd_stricmp(n, "ICON0.PNG") || !sd_stricmp(n, "ICON1.PMF") ||
           !sd_stricmp(n, "PIC1.PNG") || !sd_stricmp(n, "SND0.AT3");
}

/* FILES (12): list the files inside one save directory. */
static uint32_t do_files(uint32_t param, uint32_t size, const char *game, const char *save) {
    uint32_t fl = savedata_optional_pointer(param, size, SDP_fileList);
    if (!fl) return 0;
    if (!sr_guest_span_readable(fl, SAVEDATA_FILELIST_BYTES) ||
        !sr_guest_span_writable(fl, SAVEDATA_FILELIST_BYTES)) {
        fprintf(stderr, "savedata: FILES refused: fileList 0x%08" PRIx32 " is not a writable "
                "36-byte block\n", fl);
        return ERR_RW_BAD_PARAMS_UNMEASURED;
    }
    uint32_t maxSec = MEM_R32(fl + 0), maxNorm = MEM_R32(fl + 4), maxSys = MEM_R32(fl + 8);
    uint32_t pSec = MEM_R32(fl + 24), pNorm = MEM_R32(fl + 28), pSys = MEM_R32(fl + 32);
    char dir[PATH_MAX];
    char **names = NULL;
    size_t name_count = 0;
    /* The directory's state, once: dir_exists, inside it, refuses a directory that resolves
     * outside the Memory Stick root (a junction), which then reads as not known. */
    const int state = save_dir(dir, sizeof(dir), game, save) ? save_dir_state(dir) : 0;
    /* No such save: RW_NO_DATA (PSP, deletedata), and the counts, entries and list pointers are
     * left as the game wrote them (PSP-HLE-SAVEDATA-NODATA-001, CAPTURED on a PSP-3000). */
    if (state == 0) return ERR_RW_NO_DATA;
    /* Something at that name that is not known to be a directory, or a directory that cannot
     * be settled or listed: an access error, not "no save". What a PSP returns for a directory
     * it cannot read is UNMEASURED; the code is the LOAD-family access error main returned when
     * the directory could not be settled. */
    if (state < 0 || !savedata_recover(dir)) {
        MEM_W32(fl + 12, 0); MEM_W32(fl + 16, 0); MEM_W32(fl + 20, 0);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    /* A directory without PARAM.SFO: RW_DATA_BROKEN, and the counts are left as the game wrote
     * them. pspautotests loadbroken and deletebroken print one system entry after every such
     * FILES call, the count an earlier call returned, so a PSP does not clear them. */
    if (savedata_member_state(dir, "PARAM.SFO") == 0) return ERR_RW_DATA_BROKEN;
    if (!savedata_sorted_names(dir, &names, &name_count)) {
        MEM_W32(fl + 12, 0); MEM_W32(fl + 16, 0); MEM_W32(fl + 20, 0);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    /* Each regular file once: a system file in the system list, any other file in the normal
     * list and again in the secure list (data files are also "secure"). */
    typedef struct { const char *name; uint64_t size; int64_t mtime; int sys; } FileRow;
    FileRow *rows = name_count ? (FileRow *)calloc(name_count, sizeof(*rows)) : NULL;
    if (name_count && !rows) {
        free_names(names, name_count);
        return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
    }
    /* A listed file of an encrypted save is given without its header, as the size a LOAD returns:
     * PPSSPP's rule for its secure list, UNMEASURED on a PSP ("an encrypted save"). Where the host
     * cannot read PARAM.SFO every file keeps the size it has on disk. */
    uint8_t flag = 0, *sfo = NULL;
    uint32_t sfo_n = 0;
    unsigned spellings = 0;
    save_crypt_close();
    if (savedata_crypt_sfo(dir, &flag, &sfo, &sfo_n, &spellings) > 0 && flag)
        save_crypt_adopt(flag, sfo, sfo_n, spellings);
    uint32_t nSec = 0, nNorm = 0, nSys = 0, found = 0;
    for (size_t i = 0; rows && i < name_count; i++) {
        const char *name = names[i];
        uint64_t fsize = 0;
        int64_t mtime = 0;
        if (name[0] == '.' || !path_sanitize(name)) continue;
        if (!host_file_stat(dir, name, &fsize, &mtime)) continue;
        rows[found].name = name;
        rows[found].size = s_sd_crypt.mode && fsize >= NK_SAVECRYPT_HEADER && !is_system_file(name) &&
                           save_crypt_entry(name) ? fsize - NK_SAVECRYPT_HEADER : fsize;
        rows[found].mtime = mtime;
        rows[found].sys = is_system_file(name);
        if (rows[found].sys) nSys++;
        else { nNorm++; nSec++; }
        found++;
    }
    uint32_t wSec = nSec < maxSec ? nSec : maxSec, wNorm = nNorm < maxNorm ? nNorm : maxNorm;
    uint32_t wSys = nSys < maxSys ? nSys : maxSys;
    if (!savedata_entries_writable(pSec, pSec ? wSec : 0u, SAVEDATA_FILELIST_ENTRY) ||
        !savedata_entries_writable(pNorm, pNorm ? wNorm : 0u, SAVEDATA_FILELIST_ENTRY) ||
        !savedata_entries_writable(pSys, pSys ? wSys : 0u, SAVEDATA_FILELIST_ENTRY)) {
        fprintf(stderr, "savedata: FILES refused: an entry array is not writable\n");
        free(rows); free_names(names, name_count);
        return ERR_RW_BAD_PARAMS_UNMEASURED;
    }
    uint32_t iSec = 0, iNorm = 0, iSys = 0;
    for (uint32_t i = 0; i < found; i++) {
        for (int pass = 0; pass < (rows[i].sys ? 1 : 2); pass++) {
            uint32_t *at = rows[i].sys ? &iSys : pass ? &iSec : &iNorm;
            uint32_t base = rows[i].sys ? pSys : pass ? pSec : pNorm;
            uint32_t cap = rows[i].sys ? wSys : pass ? wSec : wNorm;
            if (base && *at < cap) {
                uint32_t e = base + *at * SAVEDATA_FILELIST_ENTRY;
                MEM_W32(e + 0, 0x21FF);                    /* st_mode (file) */
                MEM_W32(e + 4, 0);
                MEM_W32(e + 8, (uint32_t)rows[i].size);
                MEM_W32(e + 12, (uint32_t)(rows[i].size >> 32));
                put_psp_times(e + 16, rows[i].mtime);
                wr_fixed(e + 64, rows[i].name, 16);
            }
            (*at)++;
        }
    }
    free(rows); free_names(names, name_count);
    MEM_W32(fl + 12, wSec); MEM_W32(fl + 16, wNorm); MEM_W32(fl + 20, wSys);
    return 0;
}

/* The utility's size text: divide by 1024 through B, KB, MB and GB until the
 * value is below 1024, then "<n> <unit>". PSP recordings show "96 KB" and "128 KB"
 * (sizes.expected) and "922 MB" (PSP-HLE-SAVEDATA-GETSIZE-001). The step to GB is
 * PPSSPP's: the "1 GB" and "15 GB" free space in pspautotests is the emulator's own
 * (commits d833ba8 and 071a2a6), and the PSP recording before it (b2d726c) reads
 * "1834 MB". Free space rounds down; needed, overwrite and used space round up. */
static void savedata_space_text(uint64_t bytes, int round_up, char *out, size_t cap) {
    static const char *const units[] = { "B", "KB", "MB", "GB" };
    for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++) {
        if (bytes < 1024u) {
            snprintf(out, cap, "%" PRIu64 " %s", bytes, units[i]);
            return;
        }
        bytes = round_up ? bytes / 1024u + (bytes % 1024u != 0u) : bytes / 1024u;
    }
    snprintf(out, cap, "%" PRIu64 " TB", bytes);
}

/* Free space of the host-backed Memory Stick in whole 32 KiB sectors. Every
 * free figure a game sees (sectors, KB, text) and the GETSIZE shortfall are
 * derived from this one sector-aligned byte count, so they always agree. */
typedef struct {
    uint32_t sectors;
    uint32_t kb;
    uint64_t bytes;
    char text[24];
} SavedataFree;

static int savedata_free_space(SavedataFree *f) {
    uint64_t host_free = 0;
    if (!f || !sr_hle_memstick_free_bytes(&host_free)) return 0;
    uint64_t sectors = host_free / CLUSTER;
    if (sectors > UINT32_MAX / (CLUSTER / 0x400u)) sectors = UINT32_MAX / (CLUSTER / 0x400u);
    f->sectors = (uint32_t)sectors;
    f->kb = f->sectors * (CLUSTER / 0x400u);
    f->bytes = sectors * CLUSTER;
    savedata_space_text(f->bytes, 0, f->text, sizeof(f->text));
    return 1;
}

#define SAVEDATA_MSFREE_BYTES   20u     /* SceUtilitySavedataMsFreeInfo */
#define SAVEDATA_MSDATA_BYTES   64u     /* SceUtilitySavedataMsDataInfo: names + used info */
#define SAVEDATA_USEDDATA_BYTES 28u     /* SceUtilitySavedataUsedDataInfo */

/* SceUtilitySavedataUsedDataInfo for `bytes`, a whole number of clusters: clusters, KB, the KB as
 * text, then KB and text again counted in 32 KB clusters, which CLUSTER already is. The texts are
 * in pspautotests tests/utility/savedata/sizes.expected (revision 071a2a6f, recorded on a PSP).
 * UNMEASURED: the rounding from 1 MB up, which is PPSSPP's (SavedataParam::GetSizes). The longest
 * text, "1023 MB", fits the 8-byte field with its NUL. */
static void wr_used_space(uint32_t info, uint64_t bytes) {
    char text[24];
    savedata_space_text(bytes, 1, text, sizeof(text));
    MEM_W32(info + 0, (uint32_t)(bytes / CLUSTER));
    MEM_W32(info + 4, (uint32_t)(bytes / 0x400u));
    wr_fixed(info + 8, text, 8);
    MEM_W32(info + 16, (uint32_t)(bytes / 0x400u));
    wr_fixed(info + 20, text, 8);
}

static uint32_t do_sizes(uint32_t param, uint32_t size, const char *game) {
    uint32_t msFree = savedata_optional_pointer(param, size, SDP_msFree);
    uint32_t msData = savedata_optional_pointer(param, size, SDP_msData);
    uint32_t ud = savedata_optional_pointer(param, size, SDP_usedData);
    /* Every nested output block is checked before the first is written (#1386). */
    if ((msFree && !sr_guest_span_writable(msFree, SAVEDATA_MSFREE_BYTES)) ||
        (msData && (!sr_guest_span_readable(msData, SAVEDATA_MSDATA_BYTES) ||
                    !sr_guest_span_writable(msData, SAVEDATA_MSDATA_BYTES))) ||
        (ud && !sr_guest_span_writable(ud, SAVEDATA_USEDDATA_BYTES))) {
        fprintf(stderr, "savedata: SIZES refused: an output block (msFree 0x%08" PRIx32
                ", msData 0x%08" PRIx32 ", usedData 0x%08" PRIx32 ") is not writable\n",
                msFree, msData, ud);
        return ERR_SIZES_PARAM_UNMEASURED;
    }
    /* The save msData names, looked up before any block is written: one that cannot be looked
     * up is an access error, never SIZES_NO_DATA, which tells the game it may create the save
     * (#4164). */
    char game2[16], save2[24], dir[PATH_MAX];
    int data_state = 0;
    if (msData) {
        rd_cstr(msData + 0, game2, 14);
        rd_cstr(msData + 16, save2, 21);
        const char *owner = game2[0] ? game2 : game;
        data_state = save_dir(dir, sizeof(dir), owner, save2) ? save_dir_state(dir) : 0;
        if (data_state < 0) {
            fprintf(stderr, "savedata: SIZES PSP/SAVEDATA/%s%s lookup failed; no size is "
                    "reported for it\n", owner, save2);
            return ERR_SIZES_ACCESS_ERROR_UNMEASURED;
        }
    }
    if (msFree) {
        SavedataFree fr;
        if (!savedata_free_space(&fr)) return ERR_SIZES_ACCESS_ERROR_UNMEASURED;
        MEM_W32(msFree + 0, CLUSTER);
        MEM_W32(msFree + 4, fr.sectors);
        MEM_W32(msFree + 8, fr.kb);
        wr_fixed(msFree + 12, fr.text, 8);
    }
    int sizes_no_data = 0;
    if (msData) {
        /* info block at +36: the used space of the named save (0 if absent) */
        if (data_state > 0) {
            if (!savedata_recover(dir)) return ERR_SIZES_ACCESS_ERROR_UNMEASURED;
            /* The save's folder takes a cluster of its own: three small files are 4 clusters
             * (PSP: sizes.expected). */
            uint64_t used = CLUSTER;
            char **names = NULL;
            size_t name_count = 0;
            /* A save that cannot be listed in full has no known size: an access error, as for
             * one that cannot be settled, never the size of the files read so far (#3408). */
            if (!savedata_sorted_names(dir, &names, &name_count)) {
                fprintf(stderr, "savedata: SIZES refused: the save folder %s could not be listed "
                        "in full\n", dir);
                return ERR_SIZES_ACCESS_ERROR_UNMEASURED;
            }
            for (size_t i = 0; i < name_count; i++) {
                uint64_t fsize = 0;
                if (!path_sanitize(names[i]) || !host_file_stat(dir, names[i], &fsize, NULL))
                    continue;
                used += (fsize + CLUSTER - 1) / CLUSTER * CLUSTER;
            }
            free_names(names, name_count);
            wr_used_space(msData + 36, used);
        } else {
            /* PPSSPP SavedataParam::GetSizes: a SIZES query for a save that does NOT exist
             * zeroes the used-space block and returns SIZES_NO_DATA — that's how the game
             * learns "this is a brand-new save". Our old code always returned 0 ("it exists"),
             * so the game treated a freshly-created pilot as an overwrite of existing data and
             * skipped registering it into a profile slot (menu stayed USER:UNKNOWN). */
            MEM_W32(msData + 36, 0);
            MEM_W32(msData + 40, 0);
            wr_fixed(msData + 44, "", 8);
            MEM_W32(msData + 52, 0);
            wr_fixed(msData + 56, "", 8);
            sizes_no_data = 1;
        }
    }
    if (ud) {
        /* 64-bit: each size is the guest's and may be near 4 GiB, so neither the rounding nor
         * the sum may wrap. Five sizes below 4 GiB and two clusters total under 21 GiB, whose
         * count in clusters and in KB both fit the 32-bit fields. */
        uint64_t total = CLUSTER + CLUSTER;                 /* directory record + SFO */
        if (MEM_R8(param + SDP_fileName) != 0) {
            uint64_t ds = MEM_R32(param + SDP_dataSize);
            total += ((ds + CLUSTER - 1) / CLUSTER) * CLUSTER;
        }
        uint64_t sizes[4] = { MEM_R32(param + SDP_icon0 + 8), MEM_R32(param + SDP_icon1 + 8),
                              MEM_R32(param + SDP_pic1 + 8), MEM_R32(param + SDP_snd0 + 8) };
        for (int i = 0; i < 4; i++) total += ((sizes[i] + CLUSTER - 1) / CLUSTER) * CLUSTER;
        wr_used_space(ud, total);
    }
    return sizes_no_data ? ERR_SIZES_NO_DATA : 0;
}

static int validate_getsize_entries(uint32_t count, uint32_t entries, uint32_t *span) {
    if (!span || count > SAVEDATA_MAX_FILE_ENTRIES ||
        !sr_size_mul_ok(count, SAVEDATA_SIZE_ENTRY_BYTES, span)) {
        return 0;
    }
    if (count > 0 && (!entries || !sr_guest_span_readable(entries, *span))) return 0;
    return 1;
}

/* One sizeInfo entry (PspUtilitySavedataSizeEntry: u64 size, char name[16]). */
static int getsize_entry(uint32_t entries, uint32_t index, uint64_t *size, char *name, int name_cap) {
    uint32_t offset, entry;
    if (!size || !name || !sr_size_mul_ok(index, SAVEDATA_SIZE_ENTRY_BYTES, &offset) ||
        !sr_size_add_ok(entries, offset, &entry)) return 0;
    *size = MEM_R32(entry) | ((uint64_t)MEM_R32(entry + 4) << 32);
    rd_cstr(entry + 8, name, name_cap);
    return 1;
}

/* Bytes the named file already occupies in the save directory (0 when the save
 * or the file does not exist): the part of a write that replaces old data. */
static uint64_t getsize_existing_bytes(const char *dir, const char *name) {
    uint64_t size = 0;
    if (!dir[0] || !name[0] || savedata_is_reserved_name(name) ||
        !host_file_stat(dir, name, &size, NULL))
        return 0;
    return size;
}

static int getsize_sum_entries(uint32_t count, uint32_t entries, uint64_t per_entry_extra,
                               const char *dir, uint64_t *write_bytes, uint64_t *overwrite_bytes) {
    for (uint32_t i = 0; i < count; i++) {
        uint64_t size = 0;
        char name[17];
        if (!getsize_entry(entries, i, &size, name, (int)sizeof(name))) return 0;
        if (size > UINT64_MAX - per_entry_extra) return 0;
        size += per_entry_extra;
        if (size > UINT64_MAX - *write_bytes) return 0;
        *write_bytes += size;
        uint64_t existing = getsize_existing_bytes(dir, name);
        if (existing > UINT64_MAX - *overwrite_bytes) return 0;
        *overwrite_bytes += existing;
    }
    return 1;
}

/* A sizeInfo text field: written through its NUL and no further. Measured for a save that does
 * not exist (PSP-HLE-SAVEDATA-GETSIZE-001); a save that exists uses the same rule by analogy
 * (UNMEASURED there). */
static void wr_size_text(uint32_t addr, const char *s, int n) {
    for (int i = 0; i < n; i++) {
        MEM_W8(addr + (uint32_t)i, (uint8_t)s[i]);
        if (!s[i]) break;
    }
}

/* KB for the 32-bit sizeInfo fields, rounded up. A shortfall beyond 4 TiB is
 * not representable there and saturates at the field's maximum. */
static uint32_t getsize_kb_round_up(uint64_t bytes) {
    uint64_t kb = bytes / 0x400u + (bytes % 0x400u != 0u);
    return kb > UINT32_MAX ? UINT32_MAX : (uint32_t)kb;
}

/* GETSIZE (22): free space, and how much MORE space a save of the listed files
 * needs. On a PSP (pspautotests tests/utility/savedata/getsize.expected,
 * revision 2ed7c9c5), a zero-filled sizeInfo with no entries for a save that
 * exists changes only sectorSize, freeSectors, freeKB and freeString, and the
 * result is 0: neededKB and overwriteKB are a shortfall, 0 when the data fits,
 * never the size of the data. The entry arithmetic follows PPSSPP's
 * SavedataParam::GetSize as a behaviour reference: each secure file adds 16
 * bytes, files already in the save count as overwritable, and the needed and
 * overwrite strings are written only when there is a shortfall.
 *
 * A save that does not exist fills in the free figures and neededKB, with
 * neededString on a shortfall, and reports ERR_RW_NO_DATA; overwriteKB and
 * overwriteString stay as the game left them, and a NULL sizeInfo reports 0
 * (PSP-3000, docs/HARDWARE_ORACLE.md, PSP-HLE-SAVEDATA-GETSIZE-001). A NULL
 * sizeInfo for a save that exists reports 0 here too (UNMEASURED). A game
 * reads RW_NO_DATA as "no save yet, and this much room to make one", and
 * success as "there is a save to load".
 *
 * Measured but NOT reproduced: the shortfall figure. On the same run a PSP's
 * neededKB charged three clusters beyond the entry's size and wrapped at 32
 * bits of bytes, so its neededKB and neededString differ from the figures
 * here, which stay PPSSPP's arithmetic (64-bit, no cluster charge,
 * saturating). By that arithmetic its fit/shortfall boundary would differ
 * too (UNMEASURED: the one shortfall cell wraps). One measured cell cannot divide
 * those clusters between the entry's rounding and the save's own files, so
 * the model waits for more cells (#308). The cluster size differs too: the
 * runtime writes 0x8000, that PSP-3000's Memory Stick reported 0x10000.
 *
 * UNMEASURED: the overwrite fields and text of a save that exists. */
static uint32_t do_getsize(uint32_t param, uint32_t size, const char *game, const char *save) {
    uint32_t si = savedata_optional_pointer(param, size, SDP_sizeInfo);
    if (!si) return 0;
    if (!sr_guest_span_readable(si, SAVEDATA_SIZE_INFO_BYTES) ||
        !sr_guest_span_writable(si, SAVEDATA_SIZE_INFO_BYTES)) return 0x80110381u;
    uint32_t nSec = MEM_R32(si + 0), nNorm = MEM_R32(si + 4);
    uint32_t pSec = MEM_R32(si + 8), pNorm = MEM_R32(si + 12);
    uint32_t secSpan = 0, normSpan = 0;
    if (!validate_getsize_entries(nSec, pSec, &secSpan) ||
        !validate_getsize_entries(nNorm, pNorm, &normSpan)) return 0x80110381u;
    (void)secSpan;
    (void)normSpan;
    char dir[PATH_MAX];
    /* A save that cannot be looked up is not reported as RW_NO_DATA, "no save yet": the
     * family's access error, and sizeInfo is left as the game wrote it (#4164). */
    const int state = save_dir(dir, sizeof(dir), game, save) ? save_dir_state(dir) : 0;
    if (state < 0) {
        fprintf(stderr, "savedata: GETSIZE PSP/SAVEDATA/%s%s lookup failed; sizeInfo is left as "
                "it is\n", game, save);
        return ERR_RW_NO_MEMSTICK_UNMEASURED;
    }
    if (state > 0 && !savedata_recover(dir)) return ERR_RW_NO_MEMSTICK_UNMEASURED;
    const int exists = state > 0;
    const uint32_t result = exists ? 0u : ERR_RW_NO_DATA;
    uint64_t write_bytes = 0, overwrite_bytes = 0;
    if (!getsize_sum_entries(nSec, pSec, 0x10u, dir, &write_bytes, &overwrite_bytes) ||
        !getsize_sum_entries(nNorm, pNorm, 0u, dir, &write_bytes, &overwrite_bytes))
        return 0x80110381u;
    SavedataFree fr;
    if (!savedata_free_space(&fr)) return ERR_RW_NO_MEMSTICK_UNMEASURED;
    MEM_W32(si + 16, CLUSTER);                              /* sectorSize */
    MEM_W32(si + 20, fr.sectors);                           /* freeSectors */
    MEM_W32(si + 24, fr.kb);                                /* freeKB */
    wr_size_text(si + 28, fr.text, 8);                      /* freeString */
    if (overwrite_bytes >= write_bytes || write_bytes - overwrite_bytes < fr.bytes) {
        MEM_W32(si + 36, 0);                                /* neededKB */
        if (exists) MEM_W32(si + 48, 0);                    /* overwriteKB */
        return result;
    }
    char text[24];
    uint64_t needed = write_bytes - fr.bytes;
    MEM_W32(si + 36, getsize_kb_round_up(needed));
    savedata_space_text(needed, 1, text, sizeof(text));
    wr_size_text(si + 40, text, 8);                         /* neededString */
    if (!exists) return result;
    uint64_t overwrite = needed > overwrite_bytes ? needed - overwrite_bytes : 0;
    MEM_W32(si + 48, getsize_kb_round_up(overwrite));
    savedata_space_text(overwrite, 1, text, sizeof(text));
    wr_size_text(si + 52, text, 8);                         /* overwriteString */
    return result;
}

/* ---- list selection (#1387) ----------------------------------------------------------------
 * SceUtilitySavedataParam focus (offset 0x5c8, after newData): which row of a list-mode
 * dialog's save list holds the cursor when the dialog opens (PSPSDK psputility_savedata.h;
 * PPSSPP SceUtilitySavedataFocus and PSPSaveDialog::Init, revision c9e2afb6, as the behaviour
 * reference; UNMEASURED on a PSP). A 0x5c8-byte block ends before it, so there it reads as
 * NAME. */
#define SDP_focus 0x5c8
enum { FOCUS_NAME = 0, FOCUS_FIRSTLIST = 1, FOCUS_LASTLIST = 2, FOCUS_LATEST = 3,
       FOCUS_OLDEST = 4, FOCUS_FIRSTDATA = 5, FOCUS_LASTDATA = 6, FOCUS_FIRSTEMPTY = 7,
       FOCUS_LASTEMPTY = 8 };
#define SAVEDATA_LIST_ENTRY 20u          /* saveNameList: char[20] entries, "" ends it */

typedef struct {
    char name[24];
    int exists;             /* save_dir_state: 1 a save, 0 none, -1 cannot be looked up */
    int64_t time;
} SaveListRow;

static const SaveListRow *save_list_find(const SaveListRow *rows, size_t count, const char *name) {
    for (size_t i = 0; i < count; i++)
        if (!strcmp(rows[i].name, name)) return &rows[i];
    return NULL;
}

/* One row: whether this game's save of that name exists, and its time ("save times"). An
 * unfinished SAVE in it is settled first, so a half-written save is never judged. A row that
 * cannot be looked up may hold a save, so it is never treated as empty (#4164). */
static void save_list_add(SaveListRow *row, const char *game, const char *name, uint32_t mode) {
    char dir[PATH_MAX];
    snprintf(row->name, sizeof(row->name), "%s", name);
    row->exists = save_dir(dir, sizeof(dir), game, name) ? save_dir_lookup(dir, mode == SD_LISTALLDELETE) : 0;
    if (row->exists > 0) (void)savedata_recover(dir);
    row->time = row->exists > 0 ? savedata_save_time(dir) : 0;
    if (row->exists < 0)
        fprintf(stderr, "savedata: list row PSP/SAVEDATA/%s%s lookup failed\n", game, name);
}

/* A save that cannot be looked up stays on the list as unavailable. A choice of that row
 * cannot authorize deleting a save that became accessible after the list opened (#4362).
 * For a row that was available, do_delete still checks the directory at deletion time. */
static uint32_t save_list_choice_error(uint32_t mode, const char *game, const SaveListRow *row) {
    if ((mode != SD_LISTDELETE && mode != SD_LISTALLDELETE) || row->exists >= 0) return 0;
    fprintf(stderr, "savedata: %s refused: PSP/SAVEDATA/%s%s was unavailable\n",
            mode == SD_LISTDELETE ? "LISTDELETE" : "LISTALLDELETE", game, row->name);
    return ERR_DELETE_ACCESS_ERROR_UNMEASURED;
}

/* The row the cursor starts on (PPSSPP PSPSaveDialog::Init). LATEST and OLDEST compare the
 * save times of rows that hold a save, earliest row on a tie; every rule falls back to row 0
 * when nothing matches, and so does an unknown focus, as there. A row that cannot be looked up
 * is neither data nor empty to any rule. */
static size_t save_list_focus(const SaveListRow *rows, size_t count, uint32_t focus,
                              const char *save_name) {
    size_t pick = 0;
    int found = 0;
    switch (focus) {
        case FOCUS_NAME:
            for (size_t i = 0; i < count && !found; i++)
                if (!strcmp(rows[i].name, save_name)) { pick = i; found = 1; }
            break;
        case FOCUS_FIRSTLIST:
            break;
        case FOCUS_LASTLIST:
            pick = count - 1u;
            break;
        case FOCUS_LATEST:
        case FOCUS_OLDEST:
            for (size_t i = 0; i < count; i++) {
                if (rows[i].exists <= 0) continue;
                int better = focus == FOCUS_LATEST ? rows[i].time > rows[pick].time
                                                   : rows[i].time < rows[pick].time;
                if (!found || better) { pick = i; found = 1; }
            }
            break;
        case FOCUS_FIRSTDATA:
        case FOCUS_FIRSTEMPTY:
            for (size_t i = 0; i < count && !found; i++)
                if (rows[i].exists == (focus == FOCUS_FIRSTDATA)) { pick = i; found = 1; }
            break;
        case FOCUS_LASTDATA:
        case FOCUS_LASTEMPTY:
            for (size_t i = count; i > 0 && !found; i--)
                if (rows[i - 1u].exists == (focus == FOCUS_LASTDATA)) { pick = i - 1u; found = 1; }
            break;
        default:
            break;
    }
    return pick;
}

/* What resolve_save decided. */
typedef struct {
    int cancel;             /* the dialog closes with result CANCEL; nothing is read or written */
    int keep_previous;      /* an automatic LISTSAVE onto an existing save keeps what it replaces */
} SaveChoice;

/* The rows of a list-mode dialog (the rule is resolve_save's, below): `*entries_out` counts the
 * saveNameList names read, `*count_out` the rows they give. Returns 0, the mode's parameter
 * error when a list entry is not readable, or its access error when a "<>" entry needs a save
 * folder that cannot be listed in full. */
static uint32_t save_list_rows(uint32_t list, uint32_t mode, const char *game, SaveListRow *rows,
                               size_t *count_out, size_t *entries_out) {
    size_t count = 0, entries = 0;
    char **names = NULL;
    size_t name_count = 0;
    int names_read = 0;
    char ent[24], root[PATH_MAX], path[PATH_MAX];
    if (!savedata_root(root, sizeof(root))) return savedata_access_error(mode);
    for (; entries < SAVEDATA_MAX_FILE_ENTRIES; entries++) {
        uint32_t at = list + (uint32_t)entries * SAVEDATA_LIST_ENTRY;
        if (!sr_guest_span_readable(at, SAVEDATA_LIST_ENTRY)) {
            free_names(names, name_count);
            fprintf(stderr, "savedata: list mode %" PRIu32 " refused: saveNameList entry %zu at "
                    "0x%08" PRIx32 " is not readable\n", mode, entries, at);
            return mode == SD_LISTSAVE ? ERR_SAVE_PARAM_UNMEASURED
                 : mode == SD_LISTDELETE ? 0x80110348u /* DELETE_PARAM */ : 0x80110308u /* LOAD_PARAM */;
        }
        rd_cstr(at, ent, 21);
        if (!ent[0]) break;
        if (!strcmp(ent, "<>")) {
            if (!names_read) names_read = savedata_sorted_names(root, &names, &name_count) ? 1 : -1;
            /* "<>" names a save only a full listing can find: a save folder that is there, or
             * may be, but cannot be listed in full is the mode's access error, not a missing
             * row (#3408). No PSP/SAVEDATA has no save for it. */
            if (names_read < 0 && save_dir_state(root) != 0) {
                fprintf(stderr, "savedata: list mode %" PRIu32 " refused: the save folder %s could "
                        "not be listed in full for the \"<>\" entry\n", mode, root);
                return savedata_access_error(mode);
            }
            size_t gl = strlen(game);
            for (size_t i = 0; names_read > 0 && gl && i < name_count; i++) {
                const char *name = names[i];
                if (strncmp(name, game, gl) != 0 || !path_sanitize(name)) continue;
                if (!path_join(path, sizeof(path), root, name)) continue;
                if (!sd_host_is_dir(path)) continue;
                if (strlen(name + gl) > 20u || save_list_find(rows, count, name + gl)) continue;
                save_list_add(&rows[count], game, name + gl, mode);
                if (rows[count].exists != 0) count++;
                break;
            }
            continue;
        }
        /* Both the window and the selector identify a choice by name alone. Keep repeated
         * LISTDELETE rows in place, but never let a second lookup make an unavailable
         * choice deletable while building the same list. */
        const SaveListRow *prior = mode == SD_LISTDELETE ? save_list_find(rows, count, ent) : NULL;
        if (prior) rows[count] = *prior;
        else save_list_add(&rows[count], game, ent, mode);
        if (rows[count].exists != 0 || mode == SD_LISTSAVE) count++;
    }
    free_names(names, name_count);
    *count_out = count;
    *entries_out = entries;
    return 0;
}

/* Resolve the effective saveName (PPSSPP SavedataParam::SetPspParam and GetSaveName).
 *
 * A saveName of "<>" is the empty name. Only the list modes read saveNameList: the dialog lists
 * one row per entry in list order, LISTSAVE keeping the entries that have no save yet and
 * LISTLOAD/LISTDELETE dropping them, and a "<>" entry stands for the first save of this game,
 * in sorted directory order, that the list does not already hold. The cursor starts on the row
 * the focus field names.
 *
 * This is the path with nobody at the window (a hidden, headless or automated run). A person's
 * choice on the in-window list never comes through here: it acts on the list as it was opened
 * (sr_savedata_execute_list_choice, below). Here SR_SAVEDATA_LIST_SELECT picks: a saveName
 * chooses that row, CANCEL (or a name that is not a row) cancels. Without it:
 *  - LISTLOAD loads the focus row, as a person pressing X at once would;
 *  - LISTSAVE saves to the focus row, and when that row already holds a save, or cannot be
 *    looked up and may hold one, the version it replaces is kept (SaveChoice.keep_previous),
 *    because nobody chose to overwrite it;
 *  - LISTDELETE cancels: no save is deleted that nobody chose.
 * Every selection is logged. LISTLOAD or LISTSAVE whose list is absent or empty, or a LISTSAVE
 * list that yields no row, uses saveName. A LISTDELETE whose list is absent or empty lists
 * saveName's save as its one row. With no selector, that fallback still reports an access
 * error if the lookup failed, or cancels if the save exists (#3473). */
static uint32_t resolve_save(uint32_t param, uint32_t size, uint32_t mode, const char *game,
                             char *save, int cap, SaveChoice *choice) {
    memset(choice, 0, sizeof(*choice));
    rd_cstr(param + SDP_saveName, save, cap);
    if (mode == SD_LISTALLDELETE) {
        /* Only a confirmed row can delete. Even the unattended selector cannot choose here. */
        fprintf(stderr, "savedata: LISTALLDELETE (mode 7): no list shown, cancelled (PSP result unmeasured)\n");
        choice->cancel = 1;
        return 0;
    }
    const int isList = (mode == SD_LISTLOAD || mode == SD_LISTSAVE || mode == SD_LISTDELETE);
    if (!strcmp(save, "<>")) {
        save[0] = 0;
        if (!isList)
            fprintf(stderr, "savedata: mode %" PRIu32 ": saveName \"<>\" is the empty name: the save "
                    "named by the game name alone\n", mode);
    }
    if (!isList) return 0;
    uint32_t list = MEM_R32(param + SDP_saveNameList);

    SaveListRow rows[SAVEDATA_MAX_FILE_ENTRIES];
    size_t count = 0, entries = 0;
    const uint32_t refused = list ? save_list_rows(list, mode, game, rows, &count, &entries) : 0u;
    if (refused) return refused;
    if (!entries) {
        if (mode != SD_LISTDELETE) return 0;
        /* A LISTDELETE with no list has saveName's save as its one row, as the in-window list
         * shows it (sr_savedata_list_rows), and the rules below decide it like any listed row
         * (#3473). With no save directory there, the delete runs and finds nothing to delete. */
        save_list_add(&rows[0], game, save, mode);
        if (rows[0].exists == 0) return 0;
        count = 1;
    }

    static const char *const mode_names[] = { "LISTLOAD", "LISTSAVE", "LISTDELETE" };
    const char *mode_name = mode_names[mode - SD_LISTLOAD];
    const uint32_t focus = SDP_focus + 4u <= size ? MEM_R32(param + SDP_focus) : FOCUS_NAME;
    if (!count && mode == SD_LISTSAVE) {
        fprintf(stderr, "savedata: LISTSAVE list of %zu names has no row; saving to saveName\n", entries);
        return 0;
    }
    if (!count) {
        fprintf(stderr, "savedata: %s list of %zu names: no save exists\n", mode_name, entries);
        return mode == SD_LISTDELETE ? ERR_DELETE_NO_DATA : ERR_LOAD_NO_DATA;
    }
    size_t pick = save_list_focus(rows, count, focus, save);
    const char *select = getenv("SR_SAVEDATA_LIST_SELECT");
    if (select && *select) {
        size_t chosen = count;
        for (size_t i = 0; strcmp(select, "CANCEL") != 0 && i < count; i++)
            if (!strcmp(rows[i].name, select)) chosen = i;
        if (chosen == count) {
            fprintf(stderr, "savedata: %s cancelled by SR_SAVEDATA_LIST_SELECT=%s (%zu rows)\n",
                    mode_name, select, count);
            choice->cancel = 1;
            return 0;
        }
        pick = chosen;
    } else if (mode == SD_LISTDELETE) {
        if (!entries && rows[0].exists < 0) return save_list_choice_error(mode, game, &rows[0]);
        fprintf(stderr, "savedata: LISTDELETE of %zu rows cancelled: there is no list UI and no save "
                "is deleted that nobody chose (SR_SAVEDATA_LIST_SELECT=<saveName> chooses one)\n", count);
        choice->cancel = 1;
        return 0;
    } else if (mode == SD_LISTSAVE && rows[pick].exists != 0) {
        choice->keep_previous = 1;
    }
    snprintf(save, (size_t)cap, "%s", rows[pick].name);
    fprintf(stderr, "savedata: %s list of %zu rows, focus %" PRIu32 ": %s row %zu '%s'%s\n",
            mode_name, count, focus, select && *select ? "SR_SAVEDATA_LIST_SELECT chose" : "selects",
            pick, save, choice->keep_previous ? "; the save it replaces is kept" : "");
    return save_list_choice_error(mode, game, &rows[pick]);
}

/* The access-error result of each mode family, for a busy lock or a directory recovery left
 * failed closed. UNMEASURED (PPSSPP names); the MAKEDATA/READDATA/WRITEDATA family has no
 * access error and reports the Memory Stick as unavailable. */
static uint32_t savedata_access_error(uint32_t mode) {
    switch (mode) {
        case SD_AUTOLOAD: case SD_LOAD: case SD_LISTLOAD: case SD_FILES:
            return ERR_LOAD_ACCESS_ERROR_UNMEASURED;
        case SD_AUTOSAVE: case SD_SAVE: case SD_LISTSAVE:
            return ERR_SAVE_ACCESS_ERROR_UNMEASURED;
        case SD_LISTDELETE: case SD_LISTALLDELETE: case SD_DELETE: case SD_AUTODELETE:
            return ERR_DELETE_ACCESS_ERROR_UNMEASURED;
        case SD_SIZES:
            return ERR_SIZES_ACCESS_ERROR_UNMEASURED;
        default:
            return ERR_RW_NO_MEMSTICK_UNMEASURED;
    }
}

/* The save area could not be prepared for `mode`. A volume with no room can refuse even the save
 * folders, and a game that writes a save is then told that it is full (#5615). */
static uint32_t savedata_lock_error(uint32_t mode, int writes) {
    if (!writes || io_memstick_card_admits(0u, 1u, NULL, NULL) != 0) return savedata_access_error(mode);
    fprintf(stderr, "savedata: MEMSTICK_FULL: the card has no room for a save\n");
    return mode == SD_AUTOSAVE || mode == SD_SAVE || mode == SD_LISTSAVE ? ERR_SAVE_NOSPACE_UNMEASURED
                                                                         : ERR_RW_MS_FULL;
}

static uint32_t savedata_dispatch(uint32_t param, uint32_t size, uint32_t mode, const char *game,
                                  const char *save, const SaveChoice *choice) {
    switch (mode) {
        case SD_AUTOSAVE: case SD_SAVE: case SD_LISTSAVE:
        case SD_MAKEDATA: case SD_MAKEDATASECURE:
        case SD_WRITEDATA: case SD_WRITEDATASECURE: {
            uint32_t r = do_save(param, game, save, choice->keep_previous);
            /* The MAKEDATA/WRITEDATA family reports in its own RW codes (PPSSPP): a full volume
             * as RW_MEMSTICK_FULL, a refused name as RW_BAD_PARAMS, an access failure as an
             * unavailable Memory Stick. Only a full volume is ever reported as full. */
            if (mode != SD_AUTOSAVE && mode != SD_SAVE && mode != SD_LISTSAVE) {
                if (r == ERR_SAVE_NOSPACE_UNMEASURED) r = ERR_RW_MS_FULL;
                else if (r == ERR_SAVE_PARAM_UNMEASURED) r = ERR_RW_BAD_PARAMS_UNMEASURED;
                else if (r == ERR_SAVE_ACCESS_ERROR_UNMEASURED) r = ERR_RW_NO_MEMSTICK_UNMEASURED;
            }
            return r;
        }
        case SD_AUTOLOAD: case SD_LOAD: case SD_LISTLOAD:
            return do_load(param, game, save, 0);
        case SD_READDATA: case SD_READDATASECURE: {
            uint32_t r = do_load(param, game, save, 1);          /* PPSSPP error remap */
            if (r == ERR_LOAD_NO_DATA) r = ERR_RW_NO_DATA;
            if (r == ERR_LOAD_NOT_FOUND) r = ERR_RW_NOT_FOUND;
            if (r == ERR_LOAD_ACCESS_ERROR_UNMEASURED) r = ERR_RW_NO_MEMSTICK_UNMEASURED;
            return r;
        }
        case SD_LISTDELETE: case SD_LISTALLDELETE: case SD_DELETE: case SD_AUTODELETE:
            return do_delete(game, save);
        case SD_DELETEDATA: {
            uint32_t r = do_delete(game, save);
            if (r == ERR_DELETE_ACCESS_ERROR_UNMEASURED) r = ERR_RW_NO_MEMSTICK_UNMEASURED;
            return r == ERR_DELETE_NO_DATA ? ERR_RW_NO_DATA : r;
        }
        case SD_ERASE: case SD_ERASESECURE:
            return do_erase(param, game, save);
        case SD_LIST:
            return do_list(param, size, game);
        case SD_FILES:
            return do_files(param, size, game, save);
        case SD_SIZES:
            return do_sizes(param, size, game);
        case SD_GETSIZE:
            return do_getsize(param, size, game, save);
        default:
            /* Any mode past 22 is not implemented: a named refusal, never a success that did
             * nothing. The code is PPSSPP's SAVEDATA_ERROR_TYPE, UNMEASURED. */
            fprintf(stderr, "savedata: mode %" PRIu32 " is not implemented; refused with 0x%08x\n",
                    mode, (unsigned)ERR_TYPE_UNMEASURED);
            return ERR_TYPE_UNMEASURED;
    }
}

/* A save's title for the in-window list: PARAM.SFO SAVEDATA_TITLE, else TITLE, as UTF-8 with
 * control characters as spaces; "" when the save has neither or the text is not UTF-8. A title
 * longer than the row's field keeps its whole characters that fit. */
static void save_list_title(const char *dir, char *out, size_t cap) {
    static const char *const keys[] = { "SAVEDATA_TITLE", "TITLE" };
    uint32_t n = 0;
    out[0] = '\0';
    uint8_t *b = NULL;
    (void)sfo_read(dir, &b, &n);        /* a host failure is logged there; the row has no title */
    if (!b) return;
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]) && !out[0]; k++) {
        uint16_t fmt;
        const uint8_t *val;
        uint32_t len;
        if (!sfo_find(b, n, keys[k], &fmt, &val, &len) || fmt != 0x0204) continue;
        size_t used = 0;
        int valid = 1;
        uint32_t i = 0;
        while (i < len && val[i]) {
            const uint8_t c = val[i];
            const uint32_t more = c < 0x80u ? 0u : (c & 0xE0u) == 0xC0u ? 1u
                                : (c & 0xF0u) == 0xE0u ? 2u : (c & 0xF8u) == 0xF0u ? 3u : 4u;
            if (more == 4u || more >= len - i) {      /* a stray byte, or a sequence cut short */
                valid = 0;
                break;
            }
            for (uint32_t j = 1; j <= more; j++)
                if ((val[i + j] & 0xC0u) != 0x80u) valid = 0;
            if (!valid || used + more + 2u > cap) break;
            out[used++] = c < 0x20u ? ' ' : (char)c;
            for (uint32_t j = 1; j <= more; j++) out[used++] = (char)val[i + j];
            i += more + 1u;
        }
        out[valid ? used : 0] = '\0';
    }
    free(b);
}

/* ---- the in-window list acts on what it showed (#3389) -----------------------------------------
 * The list stays open for as long as the person takes, and the game keeps running under it. So
 * everything a choice depends on is captured when the list opens: the mode, the game name, the
 * rows and whether each held a save, and the bytes of the parameter block and of the
 * saveNameList. A choice is then carried out from this snapshot, never from a second reading of
 * the guest's words (sr_savedata_execute_list_choice). */
#define SAVEDATA_PARAM_MAX 0x600u
typedef struct {
    int open;
    uint32_t param, size, mode;
    char game[16];
    size_t count;
    SaveListRow rows[SAVEDATA_MAX_FILE_ENTRIES];
    uint8_t block[SAVEDATA_PARAM_MAX];                 /* the block, `size` bytes */
    uint32_t list;                                     /* saveNameList, or 0 */
    uint32_t list_bytes;                               /* its entries, the "" that ends them included */
    uint8_t list_raw[(SAVEDATA_MAX_FILE_ENTRIES + 1u) * SAVEDATA_LIST_ENTRY];
} SaveListSnapshot;
static SaveListSnapshot s_list_open;

/* Whether the guest's block and list still hold the bytes the list was opened on. */
static int save_list_unchanged(const SaveListSnapshot *snap) {
    if (!sr_guest_span_readable(snap->param, snap->size)) return 0;
    for (uint32_t i = 0; i < snap->size; i++)
        if (MEM_R8(snap->param + i) != snap->block[i]) return 0;
    if (!snap->list_bytes) return 1;
    if (!sr_guest_span_readable(snap->list, snap->list_bytes)) return 0;
    for (uint32_t i = 0; i < snap->list_bytes; i++)
        if (MEM_R8(snap->list + i) != snap->list_raw[i]) return 0;
    return 1;
}

/* LISTALLDELETE uses this game's directories in LIST order, even without a saveNameList.
 * A suffix must fit in full. A shortened name could delete a different save. */
static size_t save_list_all(const char *game, SaveListRow *rows) {
    char root[PATH_MAX];
    char **names = NULL;
    size_t total = 0, count = 0, gl = strlen(game);
    if (!gl || !savedata_root(root, sizeof(root))) return 0;
    if (!dir_exists(root) || !savedata_sorted_names(root, &names, &total)) return 0;
    for (size_t i = 0; i < total && count < SAVEDATA_MAX_FILE_ENTRIES; i++) {
        const char *name = names[i];
        if (name[0] == '.' || strncmp(name, game, gl) || strlen(name + gl) > SAVEDATA_LIST_ENTRY) continue;
        save_list_add(&rows[count], game, name + gl, SD_LISTALLDELETE);
        if (rows[count].exists != 0) count++;
    }
    free_names(names, total);
    return count;
}

/* The rows of a list-mode dialog a person can choose from, for the in-window list (dialog_ui.h):
 * LISTALLDELETE shows this game's saves. The other lists match resolve_save. Without a list they use
 * saveName; with a person at the window it shows that one save as its only row, so a delete or
 * an overwrite there is asked about like any other (LISTLOAD and LISTDELETE omit a known
 * absent save). Returns the number of rows written to `out` (at most `max`), with the mode in
 * *mode_out (4 through 7) and the focus row in *focus_out, and keeps
 * the snapshot the choice will act on. 0 when there is nothing to choose and the operation
 * should simply run: another mode, no row, an unreadable block or list, SR_SAVEDATA_LIST_SELECT
 * set, or the Memory Stick busy (the operation then reports that itself). Reads the Memory
 * Stick under the root lock; writes nothing to the guest. */
int sr_savedata_list_rows(uint32_t param, uint32_t size, uint32_t *mode_out, SaveListEntry *out,
                          int max, int *focus_out) {
    SaveListSnapshot *snap = &s_list_open;
    snap->open = 0;
    if (!param || !out || max <= 0 || (size != 0x5c8u && size != 0x5dcu && size != 0x600u) ||
        !sr_guest_span_readable(param, size)) return 0;
    const uint32_t mode = MEM_R32(param + SDP_mode);
    if (mode < SD_LISTLOAD || mode > SD_LISTALLDELETE) return 0;
    const uint32_t list = MEM_R32(param + SDP_saveNameList);
    const char *select = getenv("SR_SAVEDATA_LIST_SELECT");
    if ((select && *select) || s_sd_flight.active) return 0;
    char game[16], save[24], dir[PATH_MAX];
    rd_cstr(param + SDP_gameName, game, 14);
    rd_cstr(param + SDP_saveName, save, 21);
    if (!strcmp(save, "<>")) save[0] = 0;
    const int lock = savedata_lock(0);
    if (lock == SD_LOCK_BUSY) return 0;
    size_t count = 0, entries = 0;
    uint32_t refused = 0;
    if (mode == SD_LISTALLDELETE) count = save_list_all(game, snap->rows);
    else if (list) refused = save_list_rows(list, mode, game, snap->rows, &count, &entries);
    if (mode != SD_LISTALLDELETE && !refused && !entries) {
        /* No list: the one save the operation would act on is the list. */
        save_list_add(&snap->rows[0], game, save, mode);
        count = snap->rows[0].exists != 0 || mode == SD_LISTSAVE ? 1u : 0u;
    }
    if (refused || !count) {
        savedata_unlock(lock);
        return 0;
    }
    if (count > (size_t)max) count = (size_t)max;
    const uint32_t focus = SDP_focus + 4u <= size ? MEM_R32(param + SDP_focus) : FOCUS_NAME;
    for (size_t i = 0; i < count; i++) {
        SaveListEntry *e = &out[i];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", snap->rows[i].name);
        /* A row that cannot be looked up may hold a save: it is shown by its name as
         * unavailable, never as an empty row, and saving to it asks before an overwrite. */
        e->exists = snap->rows[i].exists != 0;
        if (snap->rows[i].exists < 0) snprintf(e->when, sizeof(e->when), "Unavailable");
        if (snap->rows[i].exists <= 0 || !save_dir(dir, sizeof(dir), game, snap->rows[i].name))
            continue;
        save_list_title(dir, e->title, sizeof(e->title));
        SdCivilTime c;
        sd_civil_time(snap->rows[i].time, &c);
        if (c.year)
            snprintf(e->when, sizeof(e->when), "%04d-%02d-%02d %02d:%02d", (int)c.year, (int)c.month,
                     (int)c.day, (int)c.hour, (int)c.minute);
    }
    savedata_unlock(lock);
    /* The snapshot. A list longer than the dialog can hold, or one that stops being readable,
     * opens no list: the operation runs as it does with nobody at the window. */
    const uint32_t list_bytes = entries
        ? (uint32_t)(entries < SAVEDATA_MAX_FILE_ENTRIES ? entries + 1u : entries) * SAVEDATA_LIST_ENTRY : 0u;
    if (list_bytes && !sr_guest_span_readable(list, list_bytes)) return 0;
    for (uint32_t i = 0; i < size; i++) snap->block[i] = MEM_R8(param + i);
    for (uint32_t i = 0; i < list_bytes; i++) snap->list_raw[i] = MEM_R8(list + i);
    snap->param = param;
    snap->size = size;
    snap->mode = mode;
    snprintf(snap->game, sizeof(snap->game), "%s", game);
    snap->count = count;
    snap->list = list_bytes ? list : 0u;
    snap->list_bytes = list_bytes;
    snap->open = 1;
    *mode_out = mode;
    *focus_out = (int)save_list_focus(snap->rows, count, focus, save);
    return (int)count;
}

/* One savedata operation under the root lock (savedata_lock). `chosen` is the row a person chose
 * on the in-window list, already checked against the list as it was opened; NULL resolves the
 * save from the block (resolve_save). `chosen_held_save` says whether that row was shown as a
 * save when the person chose it; one shown as unavailable was not (#5893). */
static uint32_t savedata_run(uint32_t param, uint32_t size, uint32_t mode, const char *game,
                             const char *chosen, int chosen_held_save) {
    char save[24];
    SaveChoice choice;
    const int writes = mode == SD_AUTOSAVE || mode == SD_SAVE || mode == SD_LISTSAVE ||
                       mode == SD_MAKEDATA || mode == SD_MAKEDATASECURE ||
                       mode == SD_WRITEDATA || mode == SD_WRITEDATASECURE;
    /* One operation at a time: a SAVE parked at a preemption point (savedata_preempt_point)
     * still owns the lock and its directory, and a thread that runs meanwhile cannot share them.
     * The refusal is a project choice and its code UNMEASURED: what a PSP answers to a savedata
     * call while its utility is still writing has not been measured. */
    if (s_sd_flight.active) {
        fprintf(stderr, "savedata: mode=%" PRIu32 " refused: guest thread 0x%" PRIx32 " is still "
                "inside a savedata operation\n", mode, s_sd_flight.owner);
        return savedata_access_error(mode);
    }
    const int lock = savedata_lock(writes);
    if (lock == SD_LOCK_BUSY) return savedata_lock_error(mode, writes);
    s_sd_flight.active = 1;
    s_sd_flight.owner = sched_current_uid();
    s_sd_flight.mode = mode;
    s_sd_flight.size = size;
    s_sd_flight.lock = lock;
    uint32_t r = 0;
    if (chosen) {
        char dir[PATH_MAX];
        memset(&choice, 0, sizeof(choice));
        snprintf(save, sizeof(save), "%s", chosen);
        /* The person confirmed an overwrite only for a row that showed a save. A row that was
         * empty then and holds one now, or may (it cannot be looked up), was filled behind the
         * list, and nobody saw what a row shown as unavailable holds (#5893): the version this
         * save replaces is kept, as for a save nobody was asked about. */
        if (mode == SD_LISTSAVE && !chosen_held_save && save_dir(dir, sizeof(dir), game, save) &&
            save_dir_state(dir) != 0)
            choice.keep_previous = 1;
    } else {
        r = resolve_save(param, size, mode, game, save, 21, &choice);
    }
    if (sdlog()) nk_guest_log("savedata: mode=%" PRIu32 " game='%s' save='%s'\n", mode, game, save);
    if (!r) r = choice.cancel ? SAVEDATA_DIALOG_RESULT_CANCEL
                              : savedata_dispatch(param, size, mode, game, save, &choice);
    save_crypt_close();
    memset(&s_sd_flight, 0, sizeof(s_sd_flight));
    savedata_unlock(lock);
    return r;
}

/* size is the parameter block's own size word, one of the three versions InitStart accepts
 * (0x5c8, 0x5dc, 0x600; pspautotests e2d098fc): nothing past it is read or written. The whole
 * operation runs under the root lock (savedata_lock). */
uint32_t sr_savedata_execute_sized(uint32_t param, uint32_t size) {
    if (!param || (size != 0x5c8u && size != 0x5dcu && size != 0x600u) ||
        !sr_guest_span_readable(param, size) || !sr_guest_span_writable(param, size)) return 0x80110381u;
    const uint32_t mode = MEM_R32(param + SDP_mode);
    char game[16];
    rd_cstr(param + SDP_gameName, game, 14);
    return savedata_run(param, size, mode, game, NULL, 0);
}

/* Carry out what a person chose on the in-window list: `name` is the row's saveName, or NULL
 * for a cancel. The mode, the game name and the row come from the snapshot taken when the list
 * opened (sr_savedata_list_rows), never from the block as it is now.
 *
 *  - A cancel finishes CANCEL before anything of the guest's is read.
 *  - A name that was not a row of that list finishes CANCEL.
 *  - A block or a saveNameList whose bytes differ from the snapshot finishes CANCEL, named on
 *    stderr, and nothing is loaded, saved or deleted. The operation still takes its buffers,
 *    sizes and texts from the block, so a block that changed under the dialog no longer
 *    describes what the person was shown and confirmed; a cancel changes nothing on the Memory
 *    Stick and is an answer every title already handles. What a PSP does with a block rewritten
 *    during the dialog is UNMEASURED.
 *
 * So a cancel is always a cancel, and a load never becomes a delete or an overwrite, whatever
 * the guest writes while the list is open. */
uint32_t sr_savedata_execute_list_choice(uint32_t param, uint32_t size, const char *name) {
    static SaveListSnapshot snap;                      /* scheduler thread only, like the dialog */
    static const char *const mode_names[] = { "LISTLOAD", "LISTSAVE", "LISTDELETE", "LISTALLDELETE" };
    snap = s_list_open;
    s_list_open.open = 0;                              /* a choice is for one operation only */
    if (!snap.open || snap.param != param || snap.size != size) {
        fprintf(stderr, "savedata: a list choice arrived with no open list for block 0x%08" PRIx32
                "; cancelled\n", param);
        return SAVEDATA_DIALOG_RESULT_CANCEL;
    }
    const char *mode_name = mode_names[snap.mode - SD_LISTLOAD];
    if (!name) {
        fprintf(stderr, "savedata: %s cancelled on the in-window list (%zu rows)\n", mode_name,
                snap.count);
        return SAVEDATA_DIALOG_RESULT_CANCEL;
    }
    size_t chosen = snap.count;
    for (size_t i = 0; i < snap.count; i++)
        if (!strcmp(snap.rows[i].name, name)) chosen = i;
    if (chosen == snap.count) {
        fprintf(stderr, "savedata: %s cancelled: '%s' was not a row of the list\n", mode_name, name);
        return SAVEDATA_DIALOG_RESULT_CANCEL;
    }
    if (!sr_guest_span_writable(param, size) || !save_list_unchanged(&snap)) {
        fprintf(stderr, "savedata: %s cancelled: the game changed its parameter block or save list "
                "while the list was open (mode word now %" PRIu32 "); nothing is loaded, saved or "
                "deleted\n", mode_name,
                sr_guest_span_readable(param, size) ? MEM_R32(param + SDP_mode) : 0u);
        return SAVEDATA_DIALOG_RESULT_CANCEL;
    }
    fprintf(stderr, "savedata: %s list of %zu rows: the person chose row %zu '%s'%s\n", mode_name,
            snap.count, chosen, snap.rows[chosen].name,
            snap.mode == SD_LISTSAVE && snap.rows[chosen].exists ? " and confirmed the overwrite"
                : snap.mode == SD_LISTDELETE || snap.mode == SD_LISTALLDELETE ? " and confirmed the delete" : "");
    const uint32_t refused = save_list_choice_error(snap.mode, snap.game, &snap.rows[chosen]);
    if (refused) return refused;
    /* The operation can hand the CPU to another thread (savedata_preempt_point): it works on
     * its own copies, not on the static snapshot. */
    char game[16], save[24];
    snprintf(game, sizeof(game), "%s", snap.game);
    snprintf(save, sizeof(save), "%s", snap.rows[chosen].name);
    return savedata_run(param, size, snap.mode, game, save, snap.rows[chosen].exists > 0);
}

/* Internal callers pass a full-sized (0x600-byte) block. */
uint32_t sr_savedata_execute(uint32_t param) {
    return sr_savedata_execute_sized(param, 0x600u);
}
