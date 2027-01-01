// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef SR_VFS_PATH_H
#define SR_VFS_PATH_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <errno.h>
#include "../core/nk_win32_path.h"
#define sr_vfs_strnicmp(a, b, n) _strnicmp((a), (b), (n))
#else
#include <strings.h>
#define sr_vfs_strnicmp(a, b, n) strncasecmp((a), (b), (n))
#endif

/* Windows reserved-device component check.
 *
 * A guest-supplied single component is refused when its base names a DOS reserved
 * device: CON, PRN, AUX, NUL, COM1-COM9, LPT1-LPT9. The base is the text before the
 * first '.' with trailing spaces removed. So "NUL", "NUL ", "NUL  ", "NUL." and
 * "NUL.txt" all have the base NUL and are refused. A component made only of spaces
 * and dots has an empty base and is not refused. Leading spaces are not removed, so
 * " NUL" is an ordinary name, and so are "NULL", "CONSOLE", "COM10", "LPT10", "COM0"
 * and "LPT0".
 *
 * Measured on Windows NT 10.0.26300.9711 (Windows 11), with a directory prefix and
 * CreateFileW OPEN_ALWAYS: NUL with a trailing space or dot ("NUL ", "NUL.") resolves
 * to the NUL device (FILE_TYPE_CHAR, no file created). The other refused bases were
 * not measured in the trailing-space or trailing-dot forms. On the same build, bare
 * "CON  " and "COM1." created ordinary files, so the rule refuses more than that build
 * resolves. Those names stay in the set because they are device names on other builds.
 * "nul .txt" is refused to follow the space-before-dot rule of the ISO portability
 * check (src/core/nk_iso.c), not because this build resolves it to a device.
 *
 * The rule is host-neutral and the ms0 host join applies it on every host, so
 * sceIoMkdir, sceIoRemove and sceIoRename refuse these components on POSIX too.
 * sceIoOpen on POSIX does not consult the join for the open itself, so it still
 * creates such a name as an ordinary file there. The \\?\-prefixed writable VFS route
 * does not treat devices specially, so this rejection matters where classic paths are
 * used (savedata, ms0 host join). */
static inline int sr_vfs_is_dos_device_name(const char *name, size_t len) {
    if (!name) return 0;
    size_t base_len = 0;
    while (base_len < len && name[base_len] != '.') base_len++;
    /* Trailing spaces of the base are not part of the device name. The base ends at
     * the first '.', so dots cannot appear in it. Every index read is below base_len,
     * which is at most len, so a component made only of spaces and dots reduces to
     * base_len 0 and returns 0 without reading past the component. */
    while (base_len > 0 && name[base_len - 1] == ' ') base_len--;
    /* Fast-path direct length checks to avoid 22+ strlen() calls in a loop.
     * Length 3 devices: CON, PRN, AUX, NUL.
     * Length 4 devices: COM1-COM9, LPT1-LPT9.
     * Length 5 devices: COM and LPT followed by a superscript one, two or three
     *                   (U+00B9, U+00B2, U+00B3; two bytes each in UTF-8), which
     *                   Microsoft's file-naming rules also list as device names.
     * Length 6 device:  CONIN$
     * Length 7 device:  CONOUT$ */
    if (base_len == 3) {
        return (sr_vfs_strnicmp(name, "CON", 3) == 0 ||
                sr_vfs_strnicmp(name, "PRN", 3) == 0 ||
                sr_vfs_strnicmp(name, "AUX", 3) == 0 ||
                sr_vfs_strnicmp(name, "NUL", 3) == 0);
    }
    if (base_len == 4) {
        return ((sr_vfs_strnicmp(name, "COM", 3) == 0 ||
                 sr_vfs_strnicmp(name, "LPT", 3) == 0) &&
                (name[3] >= '1' && name[3] <= '9'));
    }
    if (base_len == 5) {
        unsigned char lead = (unsigned char)name[3], trail = (unsigned char)name[4];
        return ((sr_vfs_strnicmp(name, "COM", 3) == 0 ||
                 sr_vfs_strnicmp(name, "LPT", 3) == 0) &&
                lead == 0xC2u && (trail == 0xB9u || trail == 0xB2u || trail == 0xB3u));
    }
    if (base_len == 6) {
        return (sr_vfs_strnicmp(name, "CONIN$", 6) == 0);
    }
    if (base_len == 7) {
        return (sr_vfs_strnicmp(name, "CONOUT$", 7) == 0);
    }
    return 0;
}

/* One savedata filename/component. Rejects everything Win32 would otherwise
 * reinterpret: separators (component split must happen before this runs),
 * ADS colons, wildcards, redirect metacharacters, control bytes, trailing
 * dot/space (classic normalization silently strips both, aliasing the name to
 * a different file) and reserved device bases. */
static inline int sr_vfs_is_safe_component(const char *name, size_t len) {
    if (!name || len == 0) return 0;
    if (len == 1 && name[0] == '.') return 0;
    if (len == 2 && name[0] == '.' && name[1] == '.') return 0;
    if (name[len - 1] == '.' || name[len - 1] == ' ') return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return 0;
        }
    }
    if (sr_vfs_is_dos_device_name(name, len)) return 0;
    return 1;
}

/* Host-neutral VFS path join helpers (Issue #19): sr_vfs_host_dir_path for a
 * guest path that may carry a device, sr_vfs_host_join_rel for a relative path
 * whose device a caller has already removed.
 *
 * Concatenates `root` directory and relative `guest` path:
 * - Strips a leading device specifier (e.g. "ms0:": a ':' before the first '/' or '\\')
 *   and leading slashes/backslashes from `guest`. Any later ':' is component text and
 *   is refused below; a caller that has already removed the device (sr_ms0_resolve)
 *   calls sr_vfs_host_join_rel, which strips nothing, so a component such as
 *   "DATA.BIN:stream" can never be cut down to "stream".
 * - Rejects a ".." path *component* (directory traversal), returning 0. A literal ".."
 *   between separators (or at either end) escapes the root and is refused; ".." embedded
 *   inside a name ("file..bak", "...") is an ordinary filename and is allowed.
 * - Also rejects per-component NTFS ADS syntax ("name:stream"), wildcards,
 *   redirect/control characters and DOS reserved-device components, so no
 *   guest byte can select a stream, device, or alias namespace downstream.
 * - Collapses repeated separators so "//" cannot smuggle an UNC prefix through.
 * - Ensures exactly one separator ('/' or '\\') between `root` and non-empty `guest`.
 * - Does not introduce doubled separators if `root` already has a trailing slash/backslash.
 * - Converts guest slashes to host separators (`sep`).
 * - Returns the resulting length on success (> 0), or 0 on error / overflow.
 */
static inline int sr_vfs_host_join_rel(const char *root, const char *rel, char *out, size_t max, char sep) {
    if (!root || !rel || !out || max == 0) return 0;

    const char *p = rel;
    while (*p == '/' || *p == '\\') p++;

    /* Reject only a ".." *component* -- a maximal run of non-separator characters that
     * equals exactly "..". This is what escapes the root; "..' embedded in a longer name
     * (e.g. "file..bak") stays inside the directory and is a legal PSP filename, so an
     * earlier substring test (strstr(p, "..")) rejected valid names it should have kept.
     * Both '/' and '\\' delimit components; the guest may use either. */
    for (const char *c = p; *c != '\0'; ) {
        const char *start = c;
        while (*c != '\0' && *c != '/' && *c != '\\') c++;
        size_t comp_len = (size_t)(c - start);
        if (comp_len == 2u && start[0] == '.' && start[1] == '.') return 0;
        for (size_t i = 0; i < comp_len; i++) {
            unsigned char ch = (unsigned char)start[i];
            if (ch < 0x20 || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
                return 0;
            }
        }
        if (sr_vfs_is_dos_device_name(start, comp_len)) return 0;
        while (*c == '/' || *c == '\\') c++;
    }

    size_t root_len = strlen(root);
    if (root_len >= max) return 0;
    memcpy(out, root, root_len);
    size_t n = root_len;

    if (*p != '\0' && n > 0 && n < max - 1) {
        char last = out[n - 1];
        if (last != '/' && last != '\\') {
            out[n++] = sep;
        }
    }

    while (*p != '\0' && n < max - 1) {
        char c = *p++;
        if (c == '/' || c == '\\') {
            while (*p == '/' || *p == '\\') p++;
            if (*p == '\0') break;
            c = sep;
        }
        out[n++] = c;
    }
    if (*p != '\0') {
        out[0] = '\0';
        return 0;
    }
    out[n] = '\0';
    return (int)n;
}

static inline int sr_vfs_host_dir_path(const char *root, const char *guest, char *out, size_t max, char sep) {
    if (!root || !guest || !out || max == 0) return 0;
    size_t device_len = strcspn(guest, ":/\\");
    const char *rel = guest[device_len] == ':' ? guest + device_len + 1u : guest;
    return sr_vfs_host_join_rel(root, rel, out, max, sep);
}

/* Host-neutral flat-name mapping for the legacy SR_FSDIR store. Its only caller
 * is the copy-only legacy import (hle_host.c ms0_try_legacy_flat_import), which
 * finds a file the old flat store wrote; the writable route itself
 * (host_path_alloc) resolves through sr_ms0_resolve.
 *
 * The legacy store did not mirror the guest directory tree: every guest path
 * was flattened into ONE host filename directly beneath `root`, so no guest
 * byte can select a host directory, drive, or device. The mapping is
 * exactly '/' '\\' ':' and ' ' -> '_'; every other byte passes through.
 *
 * The only guest strings whose flattened form is still a directory reference
 * are "", "." and ".." (they contain no mappable byte, so their flat form
 * would name the root itself or its parent). Those are rejected outright;
 * any other input yields a single component that cannot traverse above root.
 *
 * Returns the resulting length on success (> 0), or 0 on rejection / overflow.
 */
static inline int sr_vfs_host_flat_path(const char *root, const char *guest, char *out, size_t max) {
    if (!root || !guest || !out || max == 0) return 0;
    size_t guest_len = strlen(guest);
    if (guest_len == 0) return 0;
    if (guest_len == 1u && guest[0] == '.') return 0;
    if (guest_len == 2u && guest[0] == '.' && guest[1] == '.') return 0;

    size_t root_len = strlen(root);
    if (root_len >= max) return 0;
    memcpy(out, root, root_len);
    size_t n = root_len;

    if (n > 0 && n < max - 1) {
        char last = out[n - 1];
        if (last != '/' && last != '\\') out[n++] = '/';
    }

    for (size_t i = 0; i < guest_len; i++) {
        if (n >= max - 1) {
            out[0] = '\0';
            return 0;
        }
        char c = guest[i];
        out[n++] = (c == '/' || c == ':' || c == '\\' || c == ' ') ? '_' : c;
    }
    out[n] = '\0';
    return (int)n;
}

/* Canonical host Memory Stick root for ordinary sceIo* I/O and savedata
 * (issue #334). Both routes share this root and sr_ms0_resolve so one guest
 * path always maps to one host path.
 *
 * The root is UTF-8 on every host: every consumer converts it as UTF-8
 * (sr_vfs_canonical_root, the verified opens, sr_wide_path_alloc). On Windows
 * the narrow CRT environment (getenv) holds the value in the ANSI code page,
 * which differs from UTF-8 for any character outside ASCII, such as the user
 * name in a per-user path the launcher sets. So Windows reads the wide process
 * environment and converts it. A value that cannot be read or converted (longer
 * than the verified-path buffers, or not valid UTF-16) is reported and replaced
 * by a name Win32 refuses ('<' is not a legal file-name character), so every
 * Memory Stick operation fails closed instead of using another folder. The
 * returned string is per thread and stays valid until this thread calls again. */
#ifdef _WIN32
/* Leave room in the 4096-byte host paths for the UTF-8 root and save names. */
#define SR_MS0_ROOT_WIDE_MAX 1024
#define SR_VFS_WIDE_CAP 4096
static inline const char *sr_ms0_root(void) {
    static _Thread_local char utf8[SR_MS0_ROOT_WIDE_MAX * 3 + 1];
    static volatile LONG reported;
    wchar_t wide[SR_MS0_ROOT_WIDE_MAX];
    DWORD n = GetEnvironmentVariableW(L"SR_MEMSTICK", wide, SR_MS0_ROOT_WIDE_MAX);
    if (n == 0) return "memstick";   /* unset, or set to the empty string */
    if (n < SR_MS0_ROOT_WIDE_MAX &&
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, utf8, (int)sizeof(utf8),
                            NULL, NULL) > 0)
        return utf8;
    if (InterlockedExchange(&reported, 1) == 0)
        fprintf(stderr, "SR_MEMSTICK: the Memory Stick folder cannot be used (longer than %d "
                        "characters, or not a valid name); every Memory Stick operation fails\n",
                SR_MS0_ROOT_WIDE_MAX - 1);
    return "<SR_MEMSTICK unusable>";
}
#elif defined(__3DS__)
/* The title layout is a host build input. A launch environment cannot
 * move a title's stick into a different directory or a different archive. */
static inline const char *sr_ms0_root(void) {
#ifdef SR_LITE_TITLE_DISC_ID
    return "sdmc:/3ds/nakagawa-lite/" SR_LITE_TITLE_DISC_ID "/ms0";
#else
    return "sdmc:/3ds/nakagawa-lite/gu-cube/ms0";
#endif
}
#else
static inline const char *sr_ms0_root(void) {
    const char *r = getenv("SR_MEMSTICK");
    return (r && *r) ? r : "memstick";
}
#endif

enum sr_ms0_kind {
    SR_MS0_FOREIGN = 0,
    SR_MS0_OWNED   = 1
};

/* Classify a guest path for the unified Memory Stick namespace BEFORE any
 * host-join helper runs: sr_vfs_host_dir_path strips any device prefix, so a
 * foreign device (disc0:, kemu0:, ...) must be rejected first rather than
 * flattened into the ms root. Device-less paths are treated as owned relatives under
 * the root (legacy callers pass bare "PSP/..." strings).
 * Owned paths advance *rel to the first byte after the device colon. */
static inline int sr_ms0_classify(const char *guest, const char **rel) {
    if (!guest) return SR_MS0_FOREIGN;
    if (rel) *rel = guest;
    if (!*guest) return SR_MS0_OWNED; /* empty relative: the root itself */
    const char *colon = strchr(guest, ':');
    if (!colon) {
        if (rel) *rel = guest;
        return SR_MS0_OWNED;
    }
    size_t dlen = (size_t)(colon - guest);
    if ((dlen == 3u && sr_vfs_strnicmp(guest, "ms0", 3) == 0) ||
        (dlen == 6u && sr_vfs_strnicmp(guest, "fatms0", 6) == 0)) {
        if (rel) *rel = colon + 1;
        return SR_MS0_OWNED;
    }
    return SR_MS0_FOREIGN;
}

/* 1 when `guest` names the Memory Stick by its device: ms0: or fatms0:, in either case, with or
 * without a slash after the colon. sr_ms0_classify also owns a path that names no device; this
 * does not. Every rule for a Memory Stick descriptor asks this one question. */
static inline int sr_ms0_device_path(const char *guest) {
    return guest && strchr(guest, ':') && sr_ms0_classify(guest, NULL) == SR_MS0_OWNED;
}

/* 1 when a component of the relative Memory Stick path `rel` ends in '.' or ' ' (the
 * component "." alone excepted, which every host form resolves alike). Windows gives such a
 * name two host forms: the "\\?\" form sceIoMkdir and sceIoRename use keeps "X." literally,
 * while the classic form sceIoOpen and sceIoRemove use strips the tail and addresses "X", and
 * sceIoRmdir and sceIoChstat refuse the name (sr_vfs_is_safe_component), so the runtime could
 * create what it then cannot open or remove (#3423). The helper is host-neutral so every
 * host's selftest pins it; sr_ms0_resolve applies it on Windows only, as the contained layer's
 * host rule does, because a POSIX host stores "X." as one name on every operation. */
static inline int sr_vfs_rel_has_aliasing_tail(const char *rel) {
    if (!rel) return 0;
    for (const char *c = rel; *c != '\0'; ) {
        const char *start = c;
        while (*c != '\0' && *c != '/' && *c != '\\') c++;
        size_t comp_len = (size_t)(c - start);
        if (comp_len > 0u && !(comp_len == 1u && start[0] == '.') &&
            (start[comp_len - 1u] == '.' || start[comp_len - 1u] == ' ')) {
            return 1;
        }
        while (*c == '/' || *c == '\\') c++;
    }
    return 0;
}

/* #3387: our lock file and a complete staging name directly under PSP/SAVEDATA are private.
 * Accept either a guest path or the parent and a directory entry. */
#define SR_SAVEDATA_LOCK_NAME ".nakagawa-savedata-lock"
#define SR_INSTALL_HEAD ".nakagawa-"
#define SR_INSTALL_TAIL ".install"
#define SR_INSTALL_STAGE SR_INSTALL_HEAD "%s" SR_INSTALL_TAIL
static inline int sr_ms0_savedata_private(const char *guest, const char *child) {
    const char *p;
    if (sr_ms0_classify(guest, &p) != SR_MS0_OWNED || !p) return 0;
    const char *parent[] = {"PSP", "SAVEDATA"};
    for (unsigned i = 0; ; ) {
        p += strspn(p, "/\\");
        size_t n = strcspn(p, "/\\");
        if (n == 1 && *p == '.') { p++; continue; }
        if (i == 2) break;
        if (n != strlen(parent[i]) || sr_vfs_strnicmp(p, parent[i], n)) return 0;
        p += n;
        i++;
    }
    if (child && *p) return 0;
    if (child) p = child;
    size_t n = strcspn(p, "/\\");
    if (n == sizeof(SR_SAVEDATA_LOCK_NAME) - 1 && !sr_vfs_strnicmp(p, SR_SAVEDATA_LOCK_NAME, n)) return 1;
    const size_t head = sizeof(SR_INSTALL_HEAD) - 1, tail = sizeof(SR_INSTALL_TAIL) - 1;
    /* gameName and dataName have 1..15 and 1..19 bytes. */
    return n >= head + 2 + tail && n <= head + 34 + tail &&
           !sr_vfs_strnicmp(p, SR_INSTALL_HEAD, head) && !sr_vfs_strnicmp(p + n - tail, SR_INSTALL_TAIL, tail) &&
           sr_vfs_is_safe_component(p + head, n - head - tail);
}

/* Resolve an owned guest path under the unified Memory Stick root.
 * Returns 0 for foreign devices / NULL inputs and, on Windows, for a component ending in
 * '.' or ' ' (sr_vfs_rel_has_aliasing_tail); the caller must fail closed.
 * Otherwise writes the host path and returns its length (> 0). Empty or
 * root-only relatives resolve to the root directory itself. */
static inline int sr_ms0_resolve(const char *root, const char *guest, char *out,
                                 size_t max, char sep) {
    if (!root || !guest || !out || max == 0) return 0;
    const char *rel = NULL;
    if (sr_ms0_classify(guest, &rel) != SR_MS0_OWNED) return 0;
    if (!rel || sr_ms0_savedata_private(guest, NULL)) return 0;
    while (*rel == '/' || *rel == '\\') rel++;
#ifdef _WIN32
    if (sr_vfs_rel_has_aliasing_tail(rel)) return 0;
#endif
    if (*rel == '\0') {
        size_t root_len = strlen(root);
        if (root_len + 1u > max) return 0;
        memcpy(out, root, root_len);
        out[root_len] = '\0';
        return (int)root_len;
    }
    return sr_vfs_host_join_rel(root, rel, out, max, sep);
}

#ifdef _WIN32

#ifndef FILE_DISPOSITION_FLAG_DELETE
#define FILE_DISPOSITION_FLAG_DELETE 0x00000001
#endif
#ifndef FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
#define FILE_DISPOSITION_FLAG_POSIX_SEMANTICS 0x00000002
#endif

/* Strict UTF-8 -> UTF-16 with every '/' turned into '\\'. Returns the allocated
 * string (the caller frees it) and its length in wchar_t including the
 * terminator in *len_out, or NULL when the input is not valid UTF-8 or memory
 * runs out. */
static inline wchar_t *sr_vfs_utf8_to_wide_slashes(const char *utf8, int *len_out) {
    if (len_out) *len_out = 0;
    if (!utf8) return NULL;
    wchar_t *wide = (wchar_t *)malloc(SR_VFS_WIDE_CAP * sizeof(wchar_t));
    if (!wide) return NULL;
    if (!nk_win32_path(utf8, wide, SR_VFS_WIDE_CAP)) {
        fprintf(stderr, "Memory Stick: cannot use the host path (limit %u UTF-16 units)\n",
                SR_VFS_WIDE_CAP - 1u);
        free(wide);
        return NULL;
    }
    if (len_out) *len_out = (int)wcslen(wide) + 1;
    return wide;
}

/* MinGW's _wopendir can list an ancestor of a long save directory (#6050).
 * Keep the whole search pattern and distinguish a short read from the end. */
typedef struct {
    HANDLE find;
    WIN32_FIND_DATAW entry;
    bool first;
} SrVfsListing;

static inline bool sr_vfs_listing_open(SrVfsListing *list, const char *dir) {
    wchar_t *wide = sr_vfs_utf8_to_wide_slashes(dir, NULL);
    if (!wide) return false;
    size_t n = wcslen(wide);
    if (n + 3u > SR_VFS_WIDE_CAP) {
        fprintf(stderr, "Memory Stick: the folder path is too long to list\n");
        free(wide);
        return false;
    }
    wcscat(wide, n && wide[n - 1] == L'\\' ? L"*" : L"\\*");
    list->find = FindFirstFileW(wide, &list->entry);
    DWORD error = GetLastError();
    free(wide);
    list->first = list->find != INVALID_HANDLE_VALUE;
    return list->first || error == ERROR_FILE_NOT_FOUND;
}

static inline const wchar_t *sr_vfs_listing_next(SrVfsListing *list, int *error) {
    if (list->find == INVALID_HANDLE_VALUE) return NULL;
    if (!list->first && !FindNextFileW(list->find, &list->entry)) {
        if (GetLastError() != ERROR_NO_MORE_FILES) *error = EIO;
        return NULL;
    }
    list->first = false;
    return list->entry.cFileName;
}

static inline void sr_vfs_listing_close(SrVfsListing *list) {
    if (list->find != INVALID_HANDLE_VALUE) FindClose(list->find);
}

/* Canonical root identity (Windows).
 *
 * Resolves the configured storage root to its final absolute path ONCE, by
 * handle, and appends a trailing separator so every later containment check is
 * a prefix compare against that one canonical string. Every operation that
 * touches guest-named paths must then follow the same order:
 *
 *     OPEN -> HANDLE -> FINAL PATH VERIFY -> OPERATION
 *
 * A path that merely *looks* inside the root proves nothing on Windows: a
 * pre-planted NTFS junction or symlink re-resolves to an arbitrary target when
 * any classic API walks it. Only the final path of an open HANDLE reflects
 * where the object actually lives, and only holding that handle keeps the
 * verification and the operation pinned to the same object.
 *
 * F114-3: every final path must fit in full. GetFinalPathNameByHandleW
 * reports the required length; anything longer fails CLOSED (the operation is
 * refused), never falls back to an unverified by-name call.
 *
 * F114-4: sr_vfs_canonical_root intentionally creates the bare root directory
 * if it is missing -- utility dialogs expect the memstick hierarchy to exist,
 * and this is the single documented creation side effect. Nothing deeper than
 * the root is ever created by this helper.
 */
static inline int sr_vfs_canonical_root(const char *root_utf8, wchar_t *out, size_t cap) {
    if (!root_utf8 || !out || cap == 0) return 0;
    int need = 0;
    wchar_t *wroot = sr_vfs_utf8_to_wide_slashes(root_utf8, &need);
    if (!wroot) return 0;
    if ((size_t)need > cap) {
        free(wroot);
        return 0;
    }

    CreateDirectoryW(wroot, NULL);   /* documented F114-4 side effect: bare root only */
    HANDLE h = CreateFileW(wroot, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wroot);
    if (h == INVALID_HANDLE_VALUE) return 0;

    DWORD len = GetFinalPathNameByHandleW(h, out, (DWORD)cap, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    /* len >= cap means the final name does not fit: fail closed rather than
     * verify against a truncated prefix (F114-3). */
    if (len == 0 || len >= cap) return 0;

    if (out[len - 1] != L'\\') {
        if (len + 2 > cap) return 0;
        out[len] = L'\\';
        out[len + 1] = L'\0';
    }
    return 1;
}

/* Final-path containment for an already-open handle. The canonical root always
 * ends in L'\\', so matching that full prefix inherently aligns on a component
 * boundary: "...\\foo\\" can never prefix-match "...\\foobar", whose next byte
 * after the shared run is 'b', not the root's trailing separator. */
static inline int sr_vfs_handle_is_contained(HANDLE h, const wchar_t *canonical_root) {
    if (h == INVALID_HANDLE_VALUE || !canonical_root) return 0;
    wchar_t final_path[SR_VFS_WIDE_CAP];
    DWORD len = GetFinalPathNameByHandleW(h, final_path, (DWORD)(sizeof(final_path)/sizeof(wchar_t)),
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (len == 0 || len >= sizeof(final_path)/sizeof(final_path[0])) return 0;
    size_t root_len = wcslen(canonical_root);
    if (root_len == 0 || canonical_root[root_len - 1] != L'\\') return 0;
    /* The root itself: final name is the root without its trailing separator. */
    if (len == root_len - 1) return _wcsnicmp(final_path, canonical_root, len) == 0;
    if (len < root_len) return 0;
    /* Prefix spans the trailing separator, so children are boundary-aligned. */
    return _wcsnicmp(final_path, canonical_root, root_len) == 0;
}

/* Wide-path directory containment: opens WITHOUT FILE_FLAG_OPEN_REPARSE_POINT,
 * so a junction anywhere in the path resolves to its target's final path and is
 * rejected whenever that target lies outside the root. */
static inline int sr_vfs_dir_is_contained_wide(const wchar_t *dir, const wchar_t *canonical_root) {
    if (!dir || !canonical_root) return 0;
    HANDLE h = CreateFileW(dir, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = sr_vfs_handle_is_contained(h, canonical_root);
    CloseHandle(h);
    return ok;
}

/* UTF-8 convenience wrapper around sr_vfs_dir_is_contained_wide. */
static inline int sr_vfs_dir_is_contained(const char *dir_utf8, const wchar_t *canonical_root) {
    if (!dir_utf8 || !canonical_root) return 0;
    wchar_t *wdir = sr_vfs_utf8_to_wide_slashes(dir_utf8, NULL);
    if (!wdir) return 0;

    int ok = sr_vfs_dir_is_contained_wide(wdir, canonical_root);
    free(wdir);
    return ok;
}

/* OPEN -> HANDLE -> FINAL PATH VERIFY for one file/object path. On success the
 * caller owns *out and MUST close it; the operation happens through this very
 * handle, never by re-resolving the name. flags selects the namespace behaviour:
 * pass FILE_FLAG_OPEN_REPARSE_POINT to stay on a link OBJECT itself (delete /
 * attribute work), omit it to resolve through the link (read/write targets).
 * disposition is a CreateFileW creation disposition (OPEN_EXISTING for reads,
 * OPEN_ALWAYS for write-or-create).
 *
 * A disposition that can create or truncate (anything but OPEN_EXISTING) changes
 * the file system before the handle exists, so the final-path check after the
 * open would come too late: a junction planted in the folder above the leaf, or a
 * link at the leaf itself, would already have created or emptied a file outside
 * the root. Such an open is therefore checked first: the folder that will hold
 * the leaf is opened and its final path verified, a leaf that is already a reparse
 * point is refused, and the open itself passes FILE_FLAG_OPEN_REPARSE_POINT so a
 * link swapped in at the leaf is acted on as the link object inside the root,
 * never followed. A junction swapped in above the leaf between the folder check
 * and the open is the same residual window sr_vfs_mkdirs_contained documents; the
 * final-path check below still refuses that handle (an empty file the racing open
 * created outside stays there; nothing outside is emptied).
 *
 * A hard link has no link object to detect by path: its final path is the name
 * inside the root. So an open that can change file data refuses a file with more
 * than one link, and a truncating disposition (CREATE_ALWAYS, TRUNCATE_EXISTING) is
 * opened without truncation and cut through the handle only once that handle has
 * passed every check. Reading a file with more than one link still works. */
static inline int sr_vfs_create_target_is_contained(wchar_t *wpath, const wchar_t *canonical_root) {
    wchar_t *sep = wcsrchr(wpath, L'\\');
    if (!sep || sep == wpath || sep[1] == L'\0') return 0;
    *sep = L'\0';
    int parent_ok = sr_vfs_dir_is_contained_wide(wpath, canonical_root);
    *sep = L'\\';
    if (!parent_ok) return 0;
    DWORD attrs = GetFileAttributesW(wpath);
    return attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

#define SR_VFS_WRITE_DATA_ACCESS (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)

/* The checked open shared by the Memory Stick VFS and savedata. Returns the verified
 * handle, or INVALID_HANDLE_VALUE with *err set: the open's own Win32 error, or
 * ERROR_ACCESS_DENIED for a handle refused by the rules above. */
static inline HANDLE sr_vfs_open_verified_wide(wchar_t *wpath, DWORD desired_access, DWORD share,
                                              DWORD flags, DWORD disposition,
                                              const wchar_t *canonical_root, DWORD *err) {
    const int mutating = disposition != OPEN_EXISTING;
    const int writes_data = (desired_access & SR_VFS_WRITE_DATA_ACCESS) != 0;
    DWORD open_disposition = disposition;
    int truncate_after = 0;
    *err = ERROR_ACCESS_DENIED;
    if (disposition == CREATE_ALWAYS) {
        open_disposition = OPEN_ALWAYS;
        truncate_after = 1;
    } else if (disposition == TRUNCATE_EXISTING) {
        open_disposition = OPEN_EXISTING;
        truncate_after = 1;
    }
    if (mutating) {
        if (!sr_vfs_create_target_is_contained(wpath, canonical_root)) return INVALID_HANDLE_VALUE;
        flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    }
    HANDLE h = CreateFileW(wpath, desired_access, share, NULL, open_disposition, flags, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return INVALID_HANDLE_VALUE;
    }
    if (!sr_vfs_handle_is_contained(h, canonical_root)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if (mutating || writes_data) {
        /* A link that appeared at the leaf after the check was opened as itself, and a
         * hard link reaches a file outside the root under a name inside it: refuse both
         * rather than hand them to a writer. */
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(h, &info) ||
            (mutating && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) ||
            (writes_data && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
             info.nNumberOfLinks != 1)) {
            CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
    }
    if (truncate_after) {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
            *err = GetLastError();
            CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
    }
    *err = ERROR_SUCCESS;
    return h;
}

static inline int sr_vfs_open_contained_utf8(const char *path_utf8, DWORD desired_access,
                                             DWORD flags, DWORD disposition,
                                             const wchar_t *canonical_root, HANDLE *out) {
    if (!path_utf8 || !canonical_root || !out) return 0;
    *out = NULL;
    wchar_t *wpath = sr_vfs_utf8_to_wide_slashes(path_utf8, NULL);
    if (!wpath) return 0;

    DWORD err;
    HANDLE h = sr_vfs_open_verified_wide(wpath, desired_access,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         flags, disposition, canonical_root, &err);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) return 0;
    *out = h;
    return 1;
}

/* Delete THROUGH a verified handle (F114-1). Prefers POSIX semantics
 * (FileDispositionInfoEx): the name disappears immediately and the deletion can
 * never be redirected because no by-name syscall ever runs after verification.
 * Pre-1709 Windows falls back to FileDispositionInfo: deletion is still bound to
 * this exact verified handle (nothing re-resolves the path), but the name only
 * vanishes at CloseHandle -- that visibility window is the documented residual.
 * Returns 1 when the disposition was accepted.
 *
 * FILE_DISPOSITION_INFO_EX is a typedef, not a macro, so it cannot gate this
 * block; the flag macros it needs are defined above whenever the headers lack
 * them, and the runtime fallback below covers hosts and volumes without it. */
static inline int sr_vfs_dispose_by_handle(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE) return 0;
#if defined(FILE_DISPOSITION_FLAG_POSIX_SEMANTICS)
    {
        FILE_DISPOSITION_INFO_EX ex;
        ex.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
        if (SetFileInformationByHandle(h, FileDispositionInfoEx, &ex, sizeof(ex))) return 1;
        DWORD err = GetLastError();
        if (err != ERROR_INVALID_PARAMETER && err != ERROR_CALL_NOT_IMPLEMENTED &&
            err != ERROR_NOT_SUPPORTED) {
            return 0;
        }
    }
#endif
    {
        FILE_DISPOSITION_INFO legacy;
        legacy.DeleteFile = TRUE;
        return SetFileInformationByHandle(h, FileDispositionInfo, &legacy, sizeof(legacy)) ? 1 : 0;
    }
}

/* Contained delete of one leaf (file or link). Directories are refused: a save
 * directory's entries are removed individually, and a planted junction must
 * fail closed exactly like the old S_ISDIR check did -- never silently unlink.
 * The handle is opened with FILE_FLAG_OPEN_REPARSE_POINT so the disposition can
 * only ever affect the object named inside the root, not a link target. */
static inline int sr_vfs_delete_contained_leaf(const char *path_utf8, const wchar_t *canonical_root,
                                               int *was_dir) {
    if (was_dir) *was_dir = 0;
    HANDLE h;
    /* FILE_FLAG_BACKUP_SEMANTICS is required to open a directory at all and is
     * harmless for files; FILE_FLAG_OPEN_REPARSE_POINT pins the link object. */
    if (!sr_vfs_open_contained_utf8(path_utf8, DELETE | FILE_READ_ATTRIBUTES,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                    OPEN_EXISTING, canonical_root, &h)) {
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    int ok = 0;
    if (GetFileInformationByHandle(h, &info)) {
        if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (was_dir) *was_dir = 1;      /* refuse: fail closed on directories/links */
        } else {
            ok = sr_vfs_dispose_by_handle(h);
        }
    }
    CloseHandle(h);
    return ok;
}

/* Ordered create of every missing component BELOW the canonical root (F114-2).
 *
 * `owned_rel_utf8` names ONLY the tree below the root (the caller splits at the
 * configured root boundary). Every RAW segment must pass the component rules
 * BEFORE any Win32 API sees it: GetFullPathNameW-style normalization silently
 * rewrites "bad." into "bad" and would otherwise erase the evidence. Creation
 * then extends a buffer that STARTS as the verified canonical root, so nothing
 * can be created outside the root even while the walk is in progress:
 *   exists as a REPARSE POINT -> reject BEFORE creating anything deeper
 *   exists, not a directory   -> reject (as the POSIX sr_cd_mkdirs does)
 *   exists                    -> verify by handle, keep walking
 *   missing                   -> create, verify by handle, continue
 * A pre-planted junction therefore causes rejection before any out-of-root
 * creation. Residual swap race (a link planted between two verifications) is
 * bounded by per-level verification and documented in the PR. Buffer growth
 * beyond SR_VFS_WIDE_CAP fails closed (F114-3). */
static inline int sr_vfs_mkdirs_contained(const char *owned_rel_utf8,
                                          const wchar_t *canonical_root) {
    if (!owned_rel_utf8 || !canonical_root) return 0;
    size_t root_len = wcslen(canonical_root);
    if (root_len == 0 || canonical_root[root_len - 1] != L'\\') return 0;

    wchar_t partial[SR_VFS_WIDE_CAP];
    if (root_len + 1u > sizeof(partial)/sizeof(partial[0])) return 0;
    memcpy(partial, canonical_root, root_len * sizeof(wchar_t));
    size_t plen = root_len;

    const char *p = owned_rel_utf8;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t comp_len = (size_t)(p - start);

        char narrow[MAX_PATH * 3 + 1];
        if (comp_len == 0 || comp_len >= sizeof(narrow)) return 0;
        memcpy(narrow, start, comp_len);
        narrow[comp_len] = '\0';
        if (!sr_vfs_is_safe_component(narrow, comp_len)) return 0;

        int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, narrow, -1, NULL, 0);
        if (need <= 0) return 0;
        size_t cap_w = sizeof(partial)/sizeof(partial[0]);
        /* The root buffer already ends with a separator; keep exactly one. */
        if (plen + 1u + (size_t)need > cap_w) return 0;
        if (plen == 0 || partial[plen - 1] != L'\\') {
            partial[plen++] = L'\\';
        }
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, narrow, -1, partial + plen, need);
        plen += (size_t)need - 1u;

        DWORD attrs = GetFileAttributesW(partial);
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(partial, NULL)) return 0;
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            return 0;                     /* pre-planted link: reject before descending */
        } else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            return 0;                     /* a file holds the name: not a folder */
        }
        if (!sr_vfs_dir_is_contained_wide(partial, canonical_root)) return 0;
    }
    return 1;
}

#endif /* _WIN32 */

#endif /* SR_VFS_PATH_H */
