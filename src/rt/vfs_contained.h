// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* Contained destructive-filesystem seam (host-neutral).
 *
 * WHY THIS EXISTS
 * ---------------
 * Generic PSP/savedata logic must be able to say
 *
 *     "delete this validated contained object/tree beneath this trusted host root"
 *
 * without naming a host primitive. It must NOT say "call unlink()" (which
 * assumes POSIX) or "call SetFileInformationByHandle()" (which assumes Win32).
 * Nakagawa targets substantially more hosts than the Windows PC it is currently
 * developed on; Windows is a development host, not the architectural target.
 *
 * So this header defines ONE narrow semantic contract plus per-host backends.
 * Adding a desktop, mobile or handheld host later means implementing the entry
 * points below for that host -- it must never mean editing savedata semantics
 * again.
 *
 * THE CONTRACT
 * ------------
 *   sr_cd_root_open       bind a trusted host root ONCE, by whatever identity
 *                         the host can pin (a descriptor, a canonical name...)
 *   sr_cd_delete_leaf     delete ONE non-directory object named by a leaf name
 *                         inside a root-relative directory
 *   sr_cd_delete_dir_shallow
 *                         delete every non-directory entry of a root-relative
 *                         directory and then the directory itself
 *   sr_cd_mkdirs         create a root-relative directory tree without
 *                         following a link at any guest-named component
 *   sr_cd_open_file      open one regular file through the retained POSIX
 *                         directory descriptors (POSIX backend extension;
 *                         Windows savedata keeps its existing HANDLE route)
 *   sr_cd_mkdir_leaf     create one final directory component without
 *                         creating missing parents (POSIX guest-I/O extension)
 *   sr_cd_remove_dir_empty remove one empty directory without following links
 *                         (guest-I/O extension)
 *   sr_cd_rename_file    rename one regular file between root-relative paths
 *                         (POSIX guest-I/O extension)
 *   sr_cd_rename_leaf    give one file or directory another name inside its own
 *                         parent, never over a name (POSIX guest-I/O extension)
 *   sr_cd_delete_file    delete one regular file; reject directories, links,
 *                         and special files (POSIX guest-I/O extension)
 *   sr_cd_spell          how the host spells an existing object (POSIX extension)
 *   sr_cd_root_close      release the binding
 *
 * TWO SEPARATE GUARANTEES
 * -----------------------
 * These are different promises and are deliberately not conflated. Query them
 * with sr_cd_backend_guarantees().
 *
 *   CONTAINMENT     no operation destroys anything outside the bound root, and
 *                   no link/reparse point is ever traversed by a destructive
 *                   step. Guaranteed by every backend, unconditionally. This is
 *                   the security property.
 *
 *   OBJECT IDENTITY the object destroyed is the exact object that was bound and
 *                   verified, not whatever answers to its name at the instant
 *                   of removal. This is a correctness property and it is NOT
 *                   uniformly available:
 *
 *                     Windows  GUARANTEED for the save directory. The
 *                              disposition is set on the verified HANDLE, so no
 *                              second name resolution exists to lose.
 *                     POSIX    NOT guaranteed, because POSIX.1-2008 has no
 *                              descriptor-addressed directory removal and no
 *                              atomic compare-and-remove -- every removal
 *                              primitive (unlinkat, renameat) is name
 *                              addressed. The backend instead BINDS the
 *                              target's (st_dev, st_ino) and re-confirms it
 *                              immediately before removal, so a replacement
 *                              present at confirmation time is DETECTED and the
 *                              operation fails closed having removed nothing.
 *                              The residual window is stated exactly at
 *                              sr_cd_delete_dir_shallow.
 *
 * Nothing here claims an object-bound delete it cannot perform. A caller that
 * needs the stronger promise must test for it rather than assume it.
 *
 * PATH AND NAME POLICY IS LAYERED
 * -------------------------------
 * Three different questions, kept apart on purpose so that a generic API does
 * not become Windows-shaped by accident:
 *
 *   A. GENERIC RELATIVE-PATH GRAMMAR -- sr_cd_rel_is_canonical /
 *      sr_cd_component_is_generic, right here. Containment structure only:
 *      separators, rooted forms, empty components, dot and dot-dot, length.
 *      This layer encodes NO host's filename taboos.
 *
 *   B. PSP / TITLE COMPONENT POLICY -- owned by the savedata-facing caller
 *      (savedata.c path_sanitize / save_rel). A PSP save name must be portable
 *      between this runtime, PPSSPP and real hardware, so savedata applies the
 *      strictest common grammar to guest-chosen names. That is a title-level
 *      product decision and it does not belong in this seam.
 *
 *   C. HOST-BACKEND FILENAME RESTRICTIONS -- sr_cd_component_is_host_ok,
 *      defined by each backend. Win32 must refuse reserved device names, ADS
 *      colons, wildcards and trailing dot/space because Win32 would otherwise
 *      REINTERPRET them. POSIX has no such grammar and therefore adds nothing:
 *      imposing Win32's taboos there would make a legitimately named file
 *      undeletable, which is a bug, not extra safety.
 *
 * Every layer fails closed. A name rejected by any of them reaches no host
 * destructive primitive at all.
 *
 * LETTER CASE
 * -----------
 * A PSP's Memory Stick compares names without regard to letter case, and so do the
 * Windows and SDMC backends' file systems. The POSIX backend applies the same rule
 * itself: the exact name first, then a name that differs only in ASCII case, and a
 * create never adds a second such name (sr_cd__at_find).
 *
 * STRICT-ISO NOTE
 * ---------------
 * The POSIX backend needs POSIX.1-2008 declarations (openat, fdopendir,
 * unlinkat). Under a strict -std=cNN build glibc hides those unless a feature
 * test macro is set, so this header sets _POSIX_C_SOURCE itself when the
 * translation unit has selected no feature profile at all -- which is only
 * effective if this header is included BEFORE any system header. Consumers
 * therefore include "vfs_contained.h" first (see savedata.c). If the
 * declarations are unavailable anyway, the capability probe below refuses to
 * select a backend and the build stops.
 */

#ifndef SR_VFS_CONTAINED_H
#define SR_VFS_CONTAINED_H

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && \
    !defined(_DEFAULT_SOURCE) && !defined(_XOPEN_SOURCE) && !defined(_BSD_SOURCE) && \
    !defined(_DARWIN_C_SOURCE) && !defined(_NETBSD_SOURCE) && !defined(__BSD_VISIBLE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vfs_path.h"

/* ---- backend selection ------------------------------------------------- */

/* SR_CD_FORCE_UNSUPPORTED_BACKEND compiles the fail-closed backend on a host
 * that does have one. It exists so the unsupported-host contract is executable
 * evidence rather than a claim; production builds never define it. */
#if defined(SR_CD_FORCE_UNSUPPORTED_BACKEND)
#define SR_CD_BACKEND_NONE 1
#elif defined(__3DS__) || defined(SR_CD_TEST_FAT) || defined(SR_CD_FAT)
/* Share the link-free FAT operations with single-process newlib ports. */
#define SR_CD_BACKEND_3DS 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#if defined(SR_CD_FAT)
int sr_cd_fat_commit(const char *directory);
#elif !defined(SR_CD_TEST_FAT)
#include <3ds.h>
#endif
#elif defined(_WIN32)
#define SR_CD_BACKEND_WINDOWS 1
#include <dirent.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>      /* flock: sr_cd_lock_dir */
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
/* Capability probe, not a platform guess: a host qualifies for the
 * descriptor-relative backend only when it actually publishes the anchoring
 * primitives the contract needs. Anything missing falls through to the
 * fail-closed backend instead of degrading to pathname deletion. */
#if defined(O_DIRECTORY) && defined(O_NOFOLLOW) && defined(AT_REMOVEDIR) && \
    defined(AT_SYMLINK_NOFOLLOW)
#define SR_CD_BACKEND_POSIX_AT 1
#if defined(__linux__)
#include <sys/xattr.h>
#define SR_CD_CREATED "user.nakagawa.created"
#define SR_CD_HIDDEN "user.nakagawa.hidden"
#endif
#else
#define SR_CD_BACKEND_NONE 1
#endif
#endif

#if !defined(SR_CD_BACKEND_WINDOWS) && !defined(SR_CD_BACKEND_POSIX_AT) && \
    !defined(SR_CD_BACKEND_NONE) && !defined(SR_CD_BACKEND_3DS)
#define SR_CD_BACKEND_NONE 1
#endif

/* Losing containment must never be an accident. If no backend was selected the
 * build stops here, so a host -- or a feature-profile mistake that hides the
 * POSIX.1-2008 declarations -- cannot quietly demote savedata deletion to
 * fail-closed without somebody deciding that. Shipping a host with no backend
 * is legal, but it has to be stated: define SR_CD_ALLOW_UNSUPPORTED_HOST. */
#if defined(SR_CD_BACKEND_NONE) && !defined(SR_CD_FORCE_UNSUPPORTED_BACKEND) && \
    !defined(SR_CD_ALLOW_UNSUPPORTED_HOST)
#error "vfs_contained.h: no contained-delete backend for this host. Implement one; or, if the host is POSIX, build with a POSIX.1-2008 feature profile (-std=gnu11 or -D_POSIX_C_SOURCE=200809L); or define SR_CD_ALLOW_UNSUPPORTED_HOST to accept fail-closed savedata deletion deliberately."
#endif

/* ...and having stated it, keep stating it. SR_CD_ALLOW_UNSUPPORTED_HOST is a
 * port bring-up escape hatch: it turns savedata deletion into a permanent
 * no-op. Every translation unit compiled with it says so out loud, so it
 * cannot drift into a shipping configuration unnoticed. Two further gates back
 * this up in tools/test_savedata_spans.py: no build input in this repository
 * may define the macro, and this warning must remain unconditional. */
#if defined(SR_CD_ALLOW_UNSUPPORTED_HOST) && !defined(SR_CD_FORCE_UNSUPPORTED_BACKEND)
#warning "SR_CD_ALLOW_UNSUPPORTED_HOST: savedata deletion is DISABLED (fail-closed) in this build. Port bring-up / test configuration only -- this must never ship."
#endif

/* O_CLOEXEC is POSIX.1-2008 but keep the build alive on hosts that omit it;
 * descriptor leakage across exec is not part of the containment contract. */
#if defined(SR_CD_BACKEND_POSIX_AT) && !defined(O_CLOEXEC)
#define O_CLOEXEC 0
#endif

/* A root-RELATIVE canonical path. PSP-shaped by construction
 * ("PSP/SAVEDATA/<name>" is 30-odd bytes); the bound keeps the walk buffers
 * small enough that this seam costs an HLE coroutine almost nothing. */
#define SR_CD_REL_MAX 512
/* One path component. */
#define SR_CD_NAME_MAX 256
/* A checked host pathname for the Windows and SDMC backends. The POSIX
 * backend uses directory handles. */
#define SR_CD_HOST_PATH_MAX 4096
/* One enumeration batch and the pass ceiling for a shallow directory delete.
 * Entries are collected, the enumeration is closed, and only then are names
 * unlinked relative to the retained directory descriptor -- readdir() behaviour
 * while entries are being removed is unspecified, so the delete never depends
 * on it. Passes repeat while progress is made, so an arbitrarily large
 * directory still drains; the batch is sized for a PSP save directory (a
 * handful of files), not for one-pass completion. */
#define SR_CD_BATCH 16
#define SR_CD_MAX_PASSES 4096

typedef enum sr_cd_status {
    SR_CD_OK = 0,
    SR_CD_UNSUPPORTED_HOST, /* no backend implements the containment contract */
    SR_CD_INVALID_PATH,     /* not a canonical relative path, or not a name this host accepts */
    SR_CD_NOT_FOUND,        /* the named object does not exist */
    SR_CD_NOT_CONTAINED,    /* escaped the root, or a link/mount stood in the way */
    SR_CD_IS_DIRECTORY,     /* a directory was named where a file was required */
    SR_CD_NOT_A_DIRECTORY,  /* a non-directory was named where a directory was required */
    SR_CD_ALREADY_EXISTS,   /* a directory creation target already exists */
    SR_CD_NOT_EMPTY,        /* the tree still held entries this seam may not remove */
    SR_CD_IDENTITY_CHANGED, /* the name stopped resolving to the bound object; nothing removed */
    SR_CD_IO_ERROR,         /* the host refused the operation */
    SR_CD_READ_ONLY         /* the guest may not write or remove this file */
} sr_cd_status;

/* sceIoChstat changes are made through one verified handle. Times are UTC seconds. */
enum {
    SR_CD_MODE = 1, SR_CD_ATTR = 2, SR_CD_CREATED_TIME = 8,
    SR_CD_ACCESS_TIME = 16, SR_CD_MODIFIED_TIME = 32,
};
typedef struct {
    uint32_t fields, mode, attr;
    int64_t created, modified;
} sr_cd_changes;

typedef enum sr_cd_file_mode {
    SR_CD_FILE_READ = 0,
    SR_CD_FILE_WRITE_TRUNCATE = 1,
    SR_CD_FILE_READ_WRITE = 2,
    SR_CD_FILE_READ_WRITE_TRUNCATE = 3,
    SR_CD_FILE_READ_WRITE_APPEND = 4,
    /* sceIoOpen without PSP_O_CREAT: change an existing file, never create one. */
    SR_CD_FILE_READ_WRITE_EXISTING_TRUNCATE = 5,
    SR_CD_FILE_READ_WRITE_EXISTING_APPEND = 6,
    /* sceIoOpen with PSP_O_CREAT | PSP_O_EXCL: create a new file, never open an existing
     * one (SR_CD_ALREADY_EXISTS). */
    SR_CD_FILE_READ_WRITE_NEW = 7,
    SR_CD_FILE_READ_WRITE_NEW_APPEND = 8
} sr_cd_file_mode;

/* CALLER CONTRACT: treat EVERY non-OK status as failure.
 *
 * The distinctions above exist for diagnostics and for tests, not for control
 * flow. Backends legitimately differ in how precisely they can classify a
 * refusal -- the Windows verified-handle route cannot separate "absent" from
 * "outside the root" without a by-name probe it deliberately does not perform,
 * so it reports SR_CD_NOT_CONTAINED where POSIX reports SR_CD_NOT_FOUND. No
 * unsafe probe will ever be added merely to normalize that variance. */

/* What this build actually promises. See "TWO SEPARATE GUARANTEES" above. */
#define SR_CD_GUARANTEE_CONTAINMENT 0x1u       /* nothing outside the bound root is destroyed */
#define SR_CD_GUARANTEE_NO_LINK_TRAVERSAL 0x2u /* a link object may be removed, its target never */
#define SR_CD_GUARANTEE_TYPE_ENFORCED 0x4u     /* a file request can never remove a directory */
#define SR_CD_GUARANTEE_DIR_OBJECT_BOUND 0x8u  /* the save directory removed IS the bound object */

typedef struct sr_cd_root {
#if defined(SR_CD_BACKEND_WINDOWS)
    wchar_t canonical[MAX_PATH * 2];
    char prefix[SR_CD_HOST_PATH_MAX];
#elif defined(SR_CD_BACKEND_POSIX_AT)
    int fd;
#elif defined(SR_CD_BACKEND_3DS)
    char path[SR_CD_HOST_PATH_MAX];
#else
    int unused;
#endif
} sr_cd_root;

static inline const char *sr_cd_backend_name(void) {
#if defined(SR_CD_BACKEND_WINDOWS)
    return "windows-verified-handle";
#elif defined(SR_CD_BACKEND_POSIX_AT)
    return "posix-descriptor-relative";
#elif defined(SR_CD_BACKEND_3DS)
#ifdef SR_CD_FAT
    return "newlib-fat";
#else
    return "3ds-fat-sdmc";
#endif
#else
    return "unsupported";
#endif
}

static inline unsigned sr_cd_backend_guarantees(void) {
#if defined(SR_CD_BACKEND_WINDOWS)
    /* The directory disposition is set on the verified handle and no second
     * name resolution follows it, so the save-directory removal is object bound
     * with no residual window. */
    return SR_CD_GUARANTEE_CONTAINMENT | SR_CD_GUARANTEE_NO_LINK_TRAVERSAL |
           SR_CD_GUARANTEE_TYPE_ENFORCED | SR_CD_GUARANTEE_DIR_OBJECT_BOUND;
#elif defined(SR_CD_BACKEND_POSIX_AT)
    /* DIR_OBJECT_BOUND is deliberately absent: POSIX.1-2008 cannot express a
     * descriptor-addressed directory removal. Detection is implemented and a
     * detected replacement fails closed, but detection is not a guarantee. */
    return SR_CD_GUARANTEE_CONTAINMENT | SR_CD_GUARANTEE_NO_LINK_TRAVERSAL |
           SR_CD_GUARANTEE_TYPE_ENFORCED;
#elif defined(SR_CD_BACKEND_3DS)
    return SR_CD_GUARANTEE_CONTAINMENT | SR_CD_GUARANTEE_NO_LINK_TRAVERSAL |
           SR_CD_GUARANTEE_TYPE_ENFORCED;
#else
    return 0u;
#endif
}

/* 1 when this build can meet the containment contract. Callers use it for
 * diagnostics only: every entry point already fails closed on its own. */
static inline int sr_cd_backend_is_contained(void) {
    return (sr_cd_backend_guarantees() & SR_CD_GUARANTEE_CONTAINMENT) != 0u;
}

static inline const char *sr_cd_status_name(sr_cd_status s) {
    switch (s) {
        case SR_CD_OK: return "ok";
        case SR_CD_UNSUPPORTED_HOST: return "unsupported-host";
        case SR_CD_INVALID_PATH: return "invalid-path";
        case SR_CD_NOT_FOUND: return "not-found";
        case SR_CD_NOT_CONTAINED: return "not-contained";
        case SR_CD_IS_DIRECTORY: return "is-directory";
        case SR_CD_NOT_A_DIRECTORY: return "not-a-directory";
        case SR_CD_ALREADY_EXISTS: return "already-exists";
        case SR_CD_NOT_EMPTY: return "not-empty";
        case SR_CD_IDENTITY_CHANGED: return "identity-changed";
        case SR_CD_IO_ERROR: return "io-error";
        case SR_CD_READ_ONLY: return "read-only";
    }
    return "unknown";
}

/* Guest sceIo* handlers expose these failures as PSP kernel error codes.
 * Keep the conversion beside the shared POSIX status vocabulary so the Linux
 * HLE route and its source-owned containment tests exercise the same mapping. */
static inline uint32_t sr_cd_psp_error(sr_cd_status status) {
    switch (status) {
        case SR_CD_OK: return 0u;
        case SR_CD_NOT_FOUND: return 0x80010002u;
        case SR_CD_READ_ONLY: return 0x8001000du;
        case SR_CD_ALREADY_EXISTS: return 0x80010011u;
        case SR_CD_IS_DIRECTORY: return 0x80010015u;
        case SR_CD_NOT_A_DIRECTORY: return 0x80010014u;
        case SR_CD_NOT_EMPTY: return 0x8001005au;
        case SR_CD_INVALID_PATH:
        case SR_CD_NOT_CONTAINED: return 0x80010016u;
        default: return 0x80010005u;
    }
}

/* ======================================================================== */
/* Layer A: generic relative-path grammar. Host-independent by construction. */
/* ======================================================================== */

/* One path component, judged by the GENERIC grammar alone.
 *
 * Only what can change the STRUCTURAL meaning of a path is refused: the empty
 * name, an over-long name, "." and "..", and the canonical separator.
 *
 * Note what is deliberately NOT refused here, because none of it is a
 * containment question: a backslash, a control byte, a trailing dot, a reserved
 * device name. On POSIX every one of those is an ordinary filename byte or an
 * ordinary filename, and refusing them at this layer would make a legitimately
 * named save directory permanently undeletable -- a bug wearing the costume of
 * extra safety. They belong to Layer C (sr_cd_component_is_host_ok), which the
 * Win32 backend implements because Win32 really does reinterpret them. */
static inline int sr_cd_component_is_generic(const char *c, size_t len) {
    if (!c || len == 0 || len >= SR_CD_NAME_MAX) return 0;
    if (len == 1 && c[0] == '.') return 0;
    if (len == 2 && c[0] == '.' && c[1] == '.') return 0;
    for (size_t i = 0; i < len; i++) {
        if (c[i] == '/') return 0;  /* the one canonical separator */
        if (c[i] == '\0') return 0; /* defensive: callers pass counted spans */
    }
    return 1;
}

/* A canonical root-relative path:
 *
 *     rel := component ( "/" component )*
 *
 * '/' is THE separator of this seam, on every host. Refused with no host
 * variation whatsoever:
 *
 *     ""                     the empty path
 *     "/PSP/..."             a rooted path, forward slash
 *     "\PSP\..."             a rooted path, backslash
 *     "PSP/SAVEDATA/"        a trailing separator
 *     "PSP//SAVEDATA"        a repeated separator / empty component
 *     "PSP/./X", "PSP/../X"  a dot or dot-dot component
 *     "."  ".."              likewise as a whole path
 *     anything containing a backslash, anywhere
 *
 * The backslash rule is the one that has to be stated rather than assumed. A
 * backslash is a separator on Win32 and an ordinary filename byte on POSIX, so
 * accepting one in a PATH would make the same string name different objects on
 * different hosts -- the seam would have a host-dependent grammar, which is
 * precisely what it exists to prevent. Rather than silently adopt one host's
 * answer, the generic grammar refuses the character outright at the path level
 * on every host. (Whether a backslash may appear inside a single component
 * NAME, to which no path parsing is applied, is a Layer C question: POSIX says
 * yes, Win32 says no.)
 *
 * Rooted, repeated-separator and trailing-separator forms are refused outright,
 * not accepted and silently normalized. Normalizing them causes no escape -- the
 * walk is descriptor anchored -- but it leaves the contract ambiguous and would
 * be a live hazard for any future backend that concatenates rel onto a host
 * root. */
static inline int sr_cd_rel_is_canonical(const char *rel) {
    if (!rel) return 0;
    size_t n = strlen(rel);
    if (n == 0 || n >= SR_CD_REL_MAX) return 0;
    if (rel[0] == '/' || rel[0] == '\\') return 0;         /* rooted */
    if (rel[n - 1] == '/' || rel[n - 1] == '\\') return 0; /* trailing separator */
    if (memchr(rel, '\\', n) != NULL) return 0;            /* never a separator here */
    size_t start = 0, comps = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || rel[i] == '/') {
            /* An empty span here is a repeated separator or an empty
             * component; sr_cd_component_is_generic refuses len == 0. */
            if (!sr_cd_component_is_generic(rel + start, i - start)) return 0;
            comps++;
            start = i + 1;
        }
    }
    return comps > 0;
}

/* Split a canonical relative path into its parent path and its last component.
 * The last component is what gets destroyed; the parent is what anchors it. */
static inline int sr_cd_rel_split(const char *rel, char *parent, size_t pcap,
                                  char *last, size_t lcap) {
    if (!parent || !last || !sr_cd_rel_is_canonical(rel)) return 0;
    const char *slash = strrchr(rel, '/');
    size_t plen = slash ? (size_t)(slash - rel) : 0;
    const char *lstart = slash ? slash + 1 : rel;
    size_t llen = strlen(lstart);
    if (plen >= pcap || llen >= lcap) return 0;
    memcpy(parent, rel, plen);
    parent[plen] = '\0';
    memcpy(last, lstart, llen);
    last[llen] = '\0';
    return 1;
}

/* ---- Layer C hook: declared here, defined by each backend --------------- */
static inline int sr_cd_component_is_host_ok(const char *c, size_t len);

/* ASCII letters only, whatever the process locale: no PSP record covers other letters. */
static inline int sr_cd__ascii_ci_equal(const char *a, const char *b) {
    for (;; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x + ('a' - 'A'));
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y + ('a' - 'A'));
        if (x != y) return 0;
        if (x == '\0') return 1;
    }
}

/* A caller-supplied NAME (a leaf to erase, or one component of rel): the
 * generic grammar and then this host's grammar. Both must pass. */
static inline int sr_cd_name_is_acceptable(const char *name, size_t len) {
    return sr_cd_component_is_generic(name, len) && sr_cd_component_is_host_ok(name, len);
}

/* A canonical relative path whose every component is also acceptable to this
 * host. Layer A first, so a structurally broken path is refused identically
 * everywhere; then Layer C. */
static inline int sr_cd_rel_is_acceptable(const char *rel) {
    if (!sr_cd_rel_is_canonical(rel)) return 0;
    size_t n = strlen(rel), start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || rel[i] == '/') {
            if (!sr_cd_component_is_host_ok(rel + start, i - start)) return 0;
            start = i + 1;
        }
    }
    return 1;
}

/* A DOS device component (the join's rule, sr_vfs_is_dos_device_name) is refused by
 * the guest-facing ms0 grammar on every host. This is the one definition: the relpath
 * refusal below and sceIoOpen's refusal code (hle.c) both call it on the guest path.
 * The host layers keep their own grammar: POSIX Layer C still accepts these names for
 * the seam's direct callers. Components split on '/' and '\\', as the relpath does. */
static inline int sr_cd_ms0_guest_has_dos_device(const char *guest) {
    const char *tail = NULL;
    if (!guest || sr_ms0_classify(guest, &tail) != SR_MS0_OWNED || !tail) return 0;
    const char *p = tail;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        const char *start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        if (p > start && sr_vfs_is_dos_device_name(start, (size_t)(p - start))) return 1;
    }
    return 0;
}

/* Convert a PSP Memory Stick guest path into the seam's canonical relative
 * grammar. Device-less callers are legacy root-relative paths; ms0:/ and
 * fatms0:/ are the named root forms. Host-absolute, foreign-device, repeated
 * separators, traversal and overlong inputs fail before an operation starts. */
static inline sr_cd_status sr_cd_ms0_guest_relpath(const char *guest,
                                                    char *rel, size_t cap) {
    if (!guest || !guest[0] || !rel || cap == 0) return SR_CD_INVALID_PATH;
    const char *tail = NULL;
    if (sr_ms0_classify(guest, &tail) != SR_MS0_OWNED || !tail)
        return SR_CD_INVALID_PATH;

    if (!strchr(guest, ':')) {
        if (guest[0] == '/' || guest[0] == '\\') return SR_CD_INVALID_PATH;
    } else if (*tail == '/' || *tail == '\\') {
        tail++;
        if (*tail == '/' || *tail == '\\') return SR_CD_INVALID_PATH;
    }
    size_t len = strlen(tail);
    if (len == 0 || len >= cap) return SR_CD_INVALID_PATH;
    for (size_t i = 0; i < len; i++)
        rel[i] = tail[i] == '\\' ? '/' : tail[i];
    rel[len] = '\0';
    if (sr_cd_ms0_guest_has_dos_device(guest)) return SR_CD_INVALID_PATH;
    return sr_cd_rel_is_acceptable(rel) ? SR_CD_OK : SR_CD_INVALID_PATH;
}

/* An ENUMERATED directory entry. These names came FROM the host, so the rule is
 * the same one applied to caller-supplied names: whatever this host can
 * legitimately store, this host's Layer C accepts, and it must stay removable
 * or a save directory holding one odd filename would be undeletable. Only what
 * could change the meaning of the removal -- "." , ".." , an embedded separator
 * -- is refused generically. */
static inline int sr_cd_entry_name_is_acceptable(const char *name, size_t len) {
    return sr_cd_name_is_acceptable(name, len);
}

/* ---- deterministic test seam (never compiled into production) ----------- */
/* SR_CD_TEST_HOOKS lets a selftest act at exactly the instant a hostile actor
 * would have to act, so the object-replacement cases below are decisions rather
 * than timing races. No production build input defines it; the selftest harness
 * supplies it only for deterministic fixture execution. */
enum {
    SR_CD_HOOK_AFTER_DRAIN = 0,   /* target emptied; its name not yet re-resolved */
    SR_CD_HOOK_AFTER_CONFIRM = 1, /* identity re-confirmed; removal not yet issued */
    SR_CD_HOOK_BEFORE_FILE_OPEN = 2, /* path validated; final open not yet issued */
    SR_CD_HOOK_COUNT = 3
};

#if defined(SR_CD_TEST_HOOKS)
typedef void (*sr_cd_test_hook_fn)(void *ctx);
static sr_cd_test_hook_fn sr_cd__hook_fn[SR_CD_HOOK_COUNT];
static void *sr_cd__hook_ctx[SR_CD_HOOK_COUNT];

static inline void sr_cd_test_hook_set(int which, sr_cd_test_hook_fn fn, void *ctx) {
    if (which >= 0 && which < SR_CD_HOOK_COUNT) {
        sr_cd__hook_fn[which] = fn;
        sr_cd__hook_ctx[which] = ctx;
    }
}
static inline void sr_cd_test_hooks_clear(void) {
    for (int i = 0; i < SR_CD_HOOK_COUNT; i++) {
        sr_cd__hook_fn[i] = NULL;
        sr_cd__hook_ctx[i] = NULL;
    }
}
static inline void sr_cd__hook_fire(int which) {
    if (which >= 0 && which < SR_CD_HOOK_COUNT && sr_cd__hook_fn[which])
        sr_cd__hook_fn[which](sr_cd__hook_ctx[which]);
}
#else
#define sr_cd__hook_fire(which) ((void)(which))
#endif

/* ======================================================================== */
/* Windows backend: OPEN -> HANDLE -> FINAL PATH VERIFY -> OPERATION.       */
/* Every step delegates to the audited helpers in vfs_path.h, so this is a  */
/* re-expression of the shipped F114-1 behaviour behind the neutral seam,   */
/* not a new Windows implementation.                                        */
/* ======================================================================== */
#if defined(SR_CD_BACKEND_WINDOWS)

/* Layer C for Win32. Win32 path normalization resolves reserved device names in
 * the DOS namespace rather than the filesystem, strips trailing dots and
 * spaces, reads ':' as an ADS selector and '\' as a separator, and expands
 * wildcards -- each of those really would change which object is named.
 * sr_vfs_is_safe_component is the audited refusal for all of them. */
static inline int sr_cd_component_is_host_ok(const char *c, size_t len) {
    return sr_vfs_is_safe_component(c, len);
}

static inline int sr_cd__win_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t dl = strlen(dir), nl = strlen(name);
    if (!sr_cd_name_is_acceptable(name, nl)) return 0;
    if (dl + 1u + nl + 1u > cap) return 0;
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1u, name, nl + 1u);
    return 1;
}

static inline int sr_cd__win_dir_path(const sr_cd_root *root, const char *rel,
                                      char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%s", root->prefix, rel);
    return n > 0 && (size_t)n < cap;
}

/* Binds the canonical identity of the root exactly once. Inherited documented
 * side effect (F114-4): sr_vfs_canonical_root creates the BARE root directory
 * if it is missing. See ROOT BINDING at sr_cd_delete_dir_shallow for why the
 * two backends may legitimately bind the root differently. */
static inline sr_cd_status sr_cd_root_open(const char *root_utf8, sr_cd_root *out) {
    if (!root_utf8 || !out) return SR_CD_NOT_CONTAINED;
    size_t rl = strlen(root_utf8);
    if (rl == 0 || rl >= sizeof(out->prefix)) return SR_CD_NOT_CONTAINED;
    memcpy(out->prefix, root_utf8, rl + 1u);
    if (!sr_vfs_canonical_root(root_utf8, out->canonical,
                               sizeof(out->canonical) / sizeof(out->canonical[0])))
        return SR_CD_NOT_CONTAINED;
    return SR_CD_OK;
}

static inline void sr_cd_root_close(sr_cd_root *root) { (void)root; }

static inline sr_cd_status sr_cd_delete_leaf(const sr_cd_root *root, const char *rel_dir,
                                             const char *leaf) {
    char dir[SR_CD_HOST_PATH_MAX], path[SR_CD_HOST_PATH_MAX];
    if (!root || !leaf) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel_dir)) return SR_CD_INVALID_PATH;
    if (!sr_cd__win_dir_path(root, rel_dir, dir, sizeof(dir))) return SR_CD_INVALID_PATH;
    /* sr_cd__win_join applies sr_cd_name_is_acceptable to the leaf. */
    if (!sr_cd__win_join(path, sizeof(path), dir, leaf)) return SR_CD_INVALID_PATH;
    int was_dir = 0;
    /* The disposition rides the handle whose final path was just verified, and
     * FILE_FLAG_OPEN_REPARSE_POINT pins it to the object named inside the root
     * rather than a link target. No by-name deletion happens after the check. */
    if (sr_vfs_delete_contained_leaf(path, root->canonical, &was_dir)) return SR_CD_OK;
    return was_dir ? SR_CD_IS_DIRECTORY : SR_CD_NOT_CONTAINED;
}

/* Remove exactly one empty directory through its verified object handle.
 * Reparse points are refused so a directory link can never select its target. */
static inline sr_cd_status sr_cd_remove_dir_empty(const sr_cd_root *root,
                                                   const char *rel) {
    char path[SR_CD_HOST_PATH_MAX];
    if (!root) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel)) return SR_CD_INVALID_PATH;
    if (!sr_cd__win_dir_path(root, rel, path, sizeof(path))) return SR_CD_INVALID_PATH;
    HANDLE handle;
    if (!sr_vfs_open_contained_utf8(path, DELETE | FILE_READ_ATTRIBUTES,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                    OPEN_EXISTING, root->canonical, &handle)) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return SR_CD_NOT_FOUND;
        if (error == ERROR_DIRECTORY) return SR_CD_NOT_A_DIRECTORY;
        return SR_CD_NOT_CONTAINED;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) {
        CloseHandle(handle);
        return SR_CD_IO_ERROR;
    }
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(handle);
        return SR_CD_NOT_A_DIRECTORY;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(handle);
        return SR_CD_NOT_CONTAINED;
    }
    int removed = sr_vfs_dispose_by_handle(handle);
    DWORD error = removed ? ERROR_SUCCESS : GetLastError();
    CloseHandle(handle);
    if (removed) return SR_CD_OK;
    if (error == ERROR_DIR_NOT_EMPTY) return SR_CD_NOT_EMPTY;
    return SR_CD_IO_ERROR;
}

static inline sr_cd_status sr_cd_chstat(const sr_cd_root *root, const char *rel,
                                        const sr_cd_changes *change) {
    uint32_t mode = change->mode;
    char path[SR_CD_HOST_PATH_MAX];
    if (!root) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel)) return SR_CD_INVALID_PATH;
    if (!sr_cd__win_dir_path(root, rel, path, sizeof(path))) return SR_CD_INVALID_PATH;
    wchar_t *wide = sr_vfs_utf8_to_wide_slashes(path, NULL);
    if (!wide) return SR_CD_INVALID_PATH;
    DWORD error;
    HANDLE handle = sr_vfs_open_verified_wide(
        wide, FILE_READ_ATTRIBUTES | (change->fields ? FILE_WRITE_ATTRIBUTES : 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        OPEN_EXISTING, root->canonical, &error);
    free(wide);
    if (handle == INVALID_HANDLE_VALUE)
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? SR_CD_NOT_FOUND : SR_CD_NOT_CONTAINED;
    BY_HANDLE_FILE_INFORMATION basic;
    if (!GetFileInformationByHandle(handle, &basic)) {
        CloseHandle(handle);
        return SR_CD_IO_ERROR;
    }
    if ((basic.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        (!(basic.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && basic.nNumberOfLinks != 1)) {
        CloseHandle(handle);
        return SR_CD_NOT_CONTAINED;
    }
    if (!change->fields) {
        CloseHandle(handle);
        return SR_CD_OK;
    }
    uint32_t type = mode & 0x0000f000u;
    int is_dir = (basic.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if ((type == 0x00002000u && is_dir) || (type == 0x00001000u && !is_dir) ||
        (type != 0u && type != 0x00002000u && type != 0x00001000u)) {
        CloseHandle(handle);
        return SR_CD_INVALID_PATH;
    }
    FILE_BASIC_INFO info;
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &info, sizeof(info))) {
        CloseHandle(handle);
        return SR_CD_IO_ERROR;
    }
    if (change->fields & SR_CD_CREATED_TIME)
        info.CreationTime.QuadPart = (change->created + 11644473600LL) * 10000000LL;
    if (change->fields & SR_CD_MODIFIED_TIME)
        info.LastWriteTime.QuadPart = (change->modified + 11644473600LL) * 10000000LL;
    if (change->fields & SR_CD_ATTR) {
        info.FileAttributes &= ~(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NORMAL);
        if (change->attr & 2u) info.FileAttributes |= FILE_ATTRIBUTE_HIDDEN;
    }
    if (change->fields & (SR_CD_MODE | SR_CD_ATTR)) {
        if (mode & 0222u) info.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
        else info.FileAttributes |= FILE_ATTRIBUTE_READONLY;
    }
    /* FileBasicInfo reads FileAttributes 0 as "leave unchanged"; a file whose only
     * attribute was READONLY needs FILE_ATTRIBUTE_NORMAL to end up with none. */
    if (info.FileAttributes == 0) info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    int changed = SetFileInformationByHandle(handle, FileBasicInfo, &info, sizeof(info));
    CloseHandle(handle);
    return changed ? SR_CD_OK : SR_CD_IO_ERROR;
}

/* ROOT BINDING (documented once, applies to both backends).
 *
 * The two backends bind the operator-configured root differently and both are
 * defensible: Windows binds the canonical NAME, POSIX binds a DESCRIPTOR (an
 * inode). If the root's own directory is renamed away after binding, Windows
 * follows the configured path and POSIX follows the original object. Neither is
 * an escape -- in both cases every operation stays beneath a root the operator
 * pointed at -- so root containment is platform-defined by design.
 *
 * That is a SEPARATE contract from final-child object identity below. Do not
 * conflate them: root binding is about WHICH ROOT, object identity is about
 * WHICH CHILD within it.
 *
 * OBJECT IDENTITY on this backend is guaranteed. One verified handle is opened
 * BEFORE the drain and the disposition is set on that same handle afterwards,
 * so the object removed is exactly the object whose containment was verified.
 * The name is never resolved a second time and there is no window in which a
 * replacement could be substituted for it.
 *
 * Known bound, stated rather than claimed away: the per-ENTRY drain below is
 * name addressed, because Win32's public API has no descriptor-relative unlink.
 * Every entry is nonetheless re-opened and containment-verified individually
 * before its own handle carries the disposition, so a substituted entry is
 * still an object inside the operator's root -- containment holds, entry-level
 * object identity does not. */
static inline sr_cd_status sr_cd_delete_dir_shallow(const sr_cd_root *root, const char *rel) {
    char dir[SR_CD_HOST_PATH_MAX], path[SR_CD_HOST_PATH_MAX];
    if (!root) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel)) return SR_CD_INVALID_PATH;
    if (!sr_cd__win_dir_path(root, rel, dir, sizeof(dir))) return SR_CD_INVALID_PATH;

    /* THE verified handle. Opened before anything is destroyed and held across
     * the whole operation; the disposition at the end rides it. Its final-path
     * check is the containment check: a junction above the directory resolves
     * outside the root and is refused, and one at the directory itself is the
     * reparse point refused below. */
    HANDLE hd;
    if (!sr_vfs_open_contained_utf8(dir, DELETE | FILE_READ_ATTRIBUTES,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                    OPEN_EXISTING, root->canonical, &hd)) {
        return SR_CD_NOT_CONTAINED;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(hd, &info)) {
        CloseHandle(hd);
        return SR_CD_IO_ERROR;
    }
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(hd);
        return SR_CD_NOT_CONTAINED;
    }
    /* A reparse point here would mean the handle names the LINK while the
     * enumeration below walks its TARGET -- two different objects. Refuse, so
     * "the object drained is the object disposed" holds unconditionally. */
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(hd);
        return SR_CD_NOT_CONTAINED;
    }

    /* The listing goes through the wide API: `dir` is UTF-8 (the Memory Stick root is UTF-8 on
     * every host), which the narrow CRT calls would read in the ANSI code page. An entry name
     * that is not valid UTF-16 cannot be named in UTF-8 and is not removed. */
    int wide_need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, NULL, 0);
    wchar_t *wdir = wide_need > 0 ? (wchar_t *)malloc((size_t)wide_need * sizeof(wchar_t)) : NULL;
    _WDIR *d = NULL;
    if (wdir) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, wdir, wide_need);
        for (wchar_t *p = wdir; *p; p++) if (*p == L'/') *p = L'\\';
        d = _wopendir(wdir);
        free(wdir);
    }
    if (!d) {
        CloseHandle(hd);
        return SR_CD_NOT_FOUND;
    }
    struct _wdirent *de;
    sr_cd_status entries = SR_CD_OK;
    while ((de = _wreaddir(d)) != NULL) {
        char name[MAX_PATH * 3 + 1];
        if (!wcscmp(de->d_name, L".") || !wcscmp(de->d_name, L"..")) continue;
        /* The join applies the entry-name rule: sr_cd_entry_name_is_acceptable is
         * sr_cd_name_is_acceptable, which sr_cd__win_join checks. */
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, de->d_name, -1, name,
                                (int)sizeof(name), NULL, NULL) <= 0 ||
            !sr_cd__win_join(path, sizeof(path), dir, name)) {
            entries = SR_CD_INVALID_PATH;
            continue;
        }
        int was_dir = 0;
        if (!sr_vfs_delete_contained_leaf(path, root->canonical, &was_dir) || was_dir) {
            entries = was_dir ? SR_CD_IS_DIRECTORY : SR_CD_NOT_CONTAINED;
        }
    }
    _wclosedir(d);

    sr_cd__hook_fire(SR_CD_HOOK_AFTER_DRAIN);
    /* No re-confirmation step exists on this backend because no re-resolution
     * does: the identity was bound by the handle before the drain. The hook is
     * fired anyway so the replacement selftest exercises both backends at the
     * same two points. */
    sr_cd__hook_fire(SR_CD_HOOK_AFTER_CONFIRM);

    int removed = sr_vfs_dispose_by_handle(hd);
    CloseHandle(hd);
    if (entries != SR_CD_OK) return entries;
    return removed ? SR_CD_OK : SR_CD_NOT_EMPTY;
}

/* ======================================================================== */
/* POSIX backend: descriptor-relative traversal and deletion.               */
/* ======================================================================== */
#elif defined(SR_CD_BACKEND_POSIX_AT)

/* Layer C for POSIX: nothing. A POSIX filename may contain any byte except '/'
 * and NUL, both already refused by Layer A. Importing Win32's device names,
 * trailing-dot rule or wildcard set here would not add safety -- it would make
 * files this host can legitimately create impossible to delete, leaving a save
 * directory permanently stuck. */
static inline int sr_cd_component_is_host_ok(const char *c, size_t len) {
    (void)c;
    (void)len;
    return 1;
}

/* One component, opened relative to an ALREADY VERIFIED directory descriptor.
 * O_NOFOLLOW applies to the final component of the pathname handed to openat,
 * and the pathname here is exactly one component -- so every component of the
 * walk is a final component and none of them may be a symbolic link. An actor
 * who swaps an intermediate save-directory component for a link therefore gets
 * ELOOP, not a redirect. */
static inline int sr_cd__at_open_dir(int parent, const char *comp) {
    return openat(parent, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* The Memory Stick's case rule: list the directory `dir_fd` already names and put into `name`
 * (SR_CD_NAME_MAX bytes) the entry that answers to it. The exact name wins; otherwise the entry
 * that differs only in case, and of several such entries the first in byte order (so upper case
 * before lower), never the first the host happens to list. Returns 1 when there is one, else 0
 * with errno ENOENT, or EIO when the listing could not be read in full.
 *
 * It yields a NAME and decides nothing else: the caller still opens or removes that name relative
 * to the same descriptor, without following a link. The cost is one directory listing, so a call
 * that creates nothing tries the exact name first and comes here only for ENOENT. */
static inline int sr_cd__at_find(int dir_fd, char *name) {
    int enum_fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = enum_fd < 0 ? NULL : fdopendir(enum_fd);
    if (!d) {
        if (enum_fd >= 0) close(enum_fd);
        errno = EIO;
        return 0;
    }
    char best[SR_CD_NAME_MAX];
    int found = 0, exact = 0, failed = 0;
    while (!exact) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            failed = errno != 0;
            break;
        }
        if (!sr_cd__ascii_ci_equal(de->d_name, name)) continue; /* so it fits `best` too */
        exact = strcmp(de->d_name, name) == 0;
        if (exact || !found || strcmp(de->d_name, best) < 0)
            memcpy(best, de->d_name, strlen(de->d_name) + 1u);
        found = 1;
    }
    closedir(d);
    if (failed || !found) {
        errno = failed ? EIO : ENOENT;
        return 0;
    }
    memcpy(name, best, strlen(best) + 1u);
    return 1;
}

/* Directly after a refused call on `name`: 1 when the refusal was ENOENT and `name` now holds
 * another spelling to try the call with once more. Otherwise 0, with errno set. */
static inline int sr_cd__at_respell(int dir_fd, char *name) {
    return errno == ENOENT && sr_cd__at_find(dir_fd, name);
}

/* sr_cd__at_open_dir with the case rule. `comp` (SR_CD_NAME_MAX bytes) then holds the host's
 * spelling. */
static inline int sr_cd__at_enter_dir(int parent, char *comp) {
    int fd = sr_cd__at_open_dir(parent, comp);
    if (fd < 0 && sr_cd__at_respell(parent, comp)) fd = sr_cd__at_open_dir(parent, comp);
    return fd;
}

/* unlinkat with the case rule; `name` as above. */
static inline int sr_cd__at_unlinkat(int dir_fd, char *name, int flags) {
    int rc = unlinkat(dir_fd, name, flags);
    if (rc != 0 && sr_cd__at_respell(dir_fd, name)) rc = unlinkat(dir_fd, name, flags);
    return rc;
}

static inline sr_cd_status sr_cd__at_open_fail(void) {
    switch (errno) {
        case ENOENT: return SR_CD_NOT_FOUND;
        case EISDIR: return SR_CD_IS_DIRECTORY;
        case ELOOP: return SR_CD_NOT_CONTAINED;
        case ENOTDIR: return SR_CD_NOT_CONTAINED;
        default: return SR_CD_IO_ERROR;
    }
}

/* Walk a canonical root-relative path to a directory descriptor. The root
 * descriptor is the anchor: it names an inode, so renaming or replacing the
 * root's PATH after binding cannot move the walk. Each subsequent component is
 * opened relative to the previous descriptor, so the namespace is never
 * re-entered from the top and no ancestor is ever re-resolved. An empty
 * relative path yields the root itself -- the caller has already applied the
 * canonical grammar, so the empty string reaches here only as the parent of a
 * single-component path. `spelled`, when not NULL, has room for `rel` and gets
 * the host's spelling of it: a name that differs only in ASCII case is as long. */
static inline sr_cd_status sr_cd__at_walk_spelled(int root_fd, const char *rel, char *spelled,
                                                  int *out_fd) {
    int cur = dup(root_fd);
    if (cur < 0) return SR_CD_IO_ERROR;
    const char *p = rel ? rel : "";
    if (spelled) memcpy(spelled, p, strlen(p) + 1u);
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        char comp[SR_CD_NAME_MAX];
        if (len >= sizeof(comp) || !sr_cd_name_is_acceptable(start, len)) {
            close(cur);
            return SR_CD_INVALID_PATH;
        }
        memcpy(comp, start, len);
        comp[len] = '\0';
        int next = sr_cd__at_enter_dir(cur, comp);
        if (next < 0) {
            sr_cd_status st = sr_cd__at_open_fail();
            close(cur);
            return st;
        }
        if (spelled) memcpy(spelled + (start - rel), comp, len);
        close(cur);
        cur = next;
        if (*p == '/') p++;
    }
    *out_fd = cur;
    return SR_CD_OK;
}

static inline sr_cd_status sr_cd__at_walk(int root_fd, const char *rel, int *out_fd) {
    return sr_cd__at_walk_spelled(root_fd, rel, NULL, out_fd);
}

/* Create a canonical root-relative directory tree while retaining the same
 * descriptor anchor used by the delete seam.  Missing components are created
 * with mkdirat() and then reopened with O_NOFOLLOW; an existing link or a
 * component that is not a directory therefore fails closed before the walk can
 * descend through it.  The caller owns the root binding, so a replacement of
 * the configured root pathname cannot redirect this operation. */
static inline sr_cd_status sr_cd_mkdirs(const sr_cd_root *root, const char *rel) {
    if (!root || root->fd < 0 || !sr_cd_rel_is_acceptable(rel))
        return SR_CD_INVALID_PATH;
    int cur = dup(root->fd);
    if (cur < 0) return SR_CD_IO_ERROR;

    const char *p = rel;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        char comp[SR_CD_NAME_MAX];
        if (len >= sizeof(comp) || !sr_cd_name_is_acceptable(start, len)) {
            close(cur);
            return SR_CD_INVALID_PATH;
        }
        memcpy(comp, start, len);
        comp[len] = '\0';

        int next = sr_cd__at_enter_dir(cur, comp);
        if (next < 0) {
            if (errno != ENOENT) {
                sr_cd_status st = sr_cd__at_open_fail();
                close(cur);
                return st;
            }
            if (mkdirat(cur, comp, 0777) != 0 && errno != EEXIST) {
                sr_cd_status st = sr_cd__at_open_fail();
                close(cur);
                return st;
            }
            /* The second descriptor-open is the decision point after a
             * create race; a link planted in the interval is ELOOP. */
            next = sr_cd__at_open_dir(cur, comp);
            if (next < 0) {
                sr_cd_status st = sr_cd__at_open_fail();
                close(cur);
                return st;
            }
        }
        close(cur);
        cur = next;
        if (*p == '/') p++;
    }
    close(cur);
    return SR_CD_OK;
}

/* Probe a root-relative directory through descriptors only.  This is used by
 * savedata's load/wildcard qualification, not as a check that precedes an
 * unsafe pathname operation. */
static inline sr_cd_status sr_cd_dir_is_contained(const sr_cd_root *root, const char *rel) {
    if (!root || root->fd < 0 || !sr_cd_rel_is_acceptable(rel))
        return SR_CD_INVALID_PATH;
    int fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, rel, &fd);
    if (st == SR_CD_OK) close(fd);
    return st;
}

/* The host's spelling of an existing object of any type, a link included, into `out`
 * (SR_CD_REL_MAX bytes): two paths name one object exactly when they spell the same. */
static inline sr_cd_status sr_cd_spell(const sr_cd_root *root, const char *rel, char *out) {
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!out || !sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)))
        return SR_CD_INVALID_PATH;
    int parent_fd = -1;
    sr_cd_status st = sr_cd__at_walk_spelled(root->fd, parent_rel, out, &parent_fd);
    if (st != SR_CD_OK) return st;
    if (!sr_cd__at_find(parent_fd, leaf)) st = sr_cd__at_open_fail();
    close(parent_fd);
    if (st != SR_CD_OK) return st;
    size_t at = strlen(parent_rel);
    if (at) out[at++] = '/';
    memcpy(out + at, leaf, strlen(leaf) + 1u);
    return SR_CD_OK;
}

/* Open one regular file relative to a retained root descriptor.  Every
 * component is opened relative to a descriptor and O_NOFOLLOW applies to the
 * final component as well, so the operation has no validation-to-fopen race.
 * fdopen() only wraps the descriptor that openat() already acquired; it never
 * resolves the guest path a second time. */
static inline sr_cd_status sr_cd_open_file(const sr_cd_root *root, const char *rel_dir,
                                            const char *leaf, sr_cd_file_mode mode,
                                            FILE **out) {
    if (out) *out = NULL;
    if (!root || root->fd < 0 || !out || !leaf)
        return SR_CD_NOT_CONTAINED;
    /* An empty rel_dir is the root itself: the parent sr_cd_rel_split gives a
     * single-component path, which sr_cd__at_walk resolves to the root descriptor
     * (mkdir, rename and remove already walk it). */
    if (!rel_dir || (rel_dir[0] && !sr_cd_rel_is_acceptable(rel_dir)) ||
        !sr_cd_name_is_acceptable(leaf, strlen(leaf)))
        return SR_CD_INVALID_PATH;

    int dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, rel_dir, &dir_fd);
    if (st != SR_CD_OK) return st;

    /* Test-only deterministic race point.  Production builds compile this to
     * a no-op; the actual openat below remains the first operation that can
     * select the final object. */
    sr_cd__hook_fire(SR_CD_HOOK_BEFORE_FILE_OPEN);

    /* Do not let a planted FIFO turn the regular-file qualification below
     * into an unbounded open wait.  O_NONBLOCK has no effect on ordinary
     * regular save files; non-regular objects are rejected after acquisition. */
    int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    const char *stdio_mode;
    if (mode == SR_CD_FILE_WRITE_TRUNCATE) {
        flags |= O_WRONLY | O_CREAT;
        stdio_mode = "wb";
    } else if (mode == SR_CD_FILE_READ) {
        flags |= O_RDONLY;
        stdio_mode = "rb";
    } else if (mode == SR_CD_FILE_READ_WRITE) {
        flags |= O_RDWR;
        stdio_mode = "r+b";
    } else if (mode == SR_CD_FILE_READ_WRITE_TRUNCATE) {
        flags |= O_RDWR | O_CREAT;
        stdio_mode = "w+b";
    } else if (mode == SR_CD_FILE_READ_WRITE_APPEND) {
        flags |= O_RDWR | O_CREAT | O_APPEND;
        stdio_mode = "a+b";
    } else if (mode == SR_CD_FILE_READ_WRITE_EXISTING_TRUNCATE) {
        flags |= O_RDWR;          /* truncated below, once the object is a regular file */
        stdio_mode = "w+b";       /* fdopen never truncates or creates */
    } else if (mode == SR_CD_FILE_READ_WRITE_EXISTING_APPEND) {
        flags |= O_RDWR | O_APPEND;
        stdio_mode = "a+b";
    } else if (mode == SR_CD_FILE_READ_WRITE_NEW) {
        flags |= O_RDWR | O_CREAT | O_EXCL;
        stdio_mode = "w+b";
    } else if (mode == SR_CD_FILE_READ_WRITE_NEW_APPEND) {
        flags |= O_RDWR | O_CREAT | O_EXCL | O_APPEND;
        stdio_mode = "a+b";
    } else {
        close(dir_fd);
        return SR_CD_INVALID_PATH;
    }

    /* The case rule. A creating mode lists the folder first, so that it opens (or, exclusive,
     * refuses) a name that differs only in case instead of adding a second one; any other mode
     * lists only when the exact name is missing. POSIX has no create that ignores case, so a name
     * another program adds between the listing and the create is not seen; the runtime itself
     * writes here from one guest thread at a time. */
    char name[SR_CD_NAME_MAX];
    memcpy(name, leaf, strlen(leaf) + 1u);
    int fd = -1;
    if (!(flags & O_CREAT) || sr_cd__at_find(dir_fd, name) || errno == ENOENT)
        fd = openat(dir_fd, name, flags, 0666);
    if (fd < 0 && !(flags & O_CREAT) && sr_cd__at_respell(dir_fd, name))
        fd = openat(dir_fd, name, flags, 0666);
    if (fd < 0) {
        /* O_EXCL refuses any existing name, a planted link included, without following it. */
        st = (flags & O_EXCL) && errno == EEXIST ? SR_CD_ALREADY_EXISTS : sr_cd__at_open_fail();
        close(dir_fd);
        return st;
    }
    close(dir_fd);

    struct stat info;
    if (fstat(fd, &info) != 0) {
        close(fd);
        return SR_CD_IO_ERROR;
    }
    /* O_NOFOLLOW cannot see a hard link: its name is inside the root while the file may be
     * outside it. A file with more than one link opens for reading only; nothing above has
     * truncated it yet (O_TRUNC is never passed). */
    if (mode != SR_CD_FILE_READ && info.st_nlink != 1) {
        close(fd);
        return SR_CD_NOT_CONTAINED;
    }
    if (!S_ISREG(info.st_mode)) {
        close(fd);
        return SR_CD_NOT_CONTAINED;
    }
    /* A privileged host can open a FAT read-only file for writing. Refuse before truncation. */
    if (mode != SR_CD_FILE_READ && !(info.st_mode & 0222)) {
        close(fd);
        return SR_CD_READ_ONLY;
    }
    if (mode == SR_CD_FILE_WRITE_TRUNCATE && ftruncate(fd, 0) != 0) {
        close(fd);
        return SR_CD_IO_ERROR;
    }
    if ((mode == SR_CD_FILE_READ_WRITE_TRUNCATE ||
         mode == SR_CD_FILE_READ_WRITE_EXISTING_TRUNCATE) && ftruncate(fd, 0) != 0) {
        close(fd);
        return SR_CD_IO_ERROR;
    }

    FILE *stream = fdopen(fd, stdio_mode);
    if (!stream) {
        close(fd);
        return SR_CD_IO_ERROR;
    }
    *out = stream;
    return SR_CD_OK;
}

/* Classify a REFUSED unlinkat. This runs only after the kernel has already
 * declined to remove the entry, so it can never itself select a victim: it is
 * diagnosis, not a check whose result a later deletion trusts. That is the
 * whole point -- the directory/non-directory distinction is enforced by
 * unlinkat's own semantics (it cannot remove a directory without AT_REMOVEDIR),
 * not by a preceding stat whose answer an attacker could invalidate. */
static inline sr_cd_status sr_cd__at_unlink_fail(int dir_fd, const char *leaf) {
    int e = errno;
    if (e == ENOENT) return SR_CD_NOT_FOUND;
    if (e == EISDIR || e == EPERM) {
        struct stat st;
        if (fstatat(dir_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
            return SR_CD_IS_DIRECTORY;
    }
    return SR_CD_IO_ERROR;
}

static inline sr_cd_status sr_cd_root_open(const char *root_utf8, sr_cd_root *out) {
    if (!root_utf8 || !*root_utf8 || !out) return SR_CD_NOT_CONTAINED;
    out->fd = -1;
    /* The root is operator-configured and therefore trusted: its own path may
     * legitimately be a symlink, so this open resolves normally. Everything
     * BELOW it is guest-influenced and never resolved that way again. */
    int fd = open(root_utf8, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? SR_CD_NOT_FOUND : SR_CD_IO_ERROR;
    out->fd = fd;
    return SR_CD_OK;
}

static inline void sr_cd_root_close(sr_cd_root *root) {
    if (root && root->fd >= 0) {
        close(root->fd);
        root->fd = -1;
    }
}

static inline sr_cd_status sr_cd_delete_leaf(const sr_cd_root *root, const char *rel_dir,
                                             const char *leaf) {
    if (!root || root->fd < 0 || !leaf) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_name_is_acceptable(leaf, strlen(leaf))) return SR_CD_INVALID_PATH;
    if (!sr_cd_rel_is_acceptable(rel_dir)) return SR_CD_INVALID_PATH;
    int dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, rel_dir, &dir_fd);
    if (st != SR_CD_OK) return st;
    /* Descriptor-relative deletion. A leaf swapped between the walk and this
     * call still resolves inside THIS directory descriptor, so the blast radius
     * cannot leave the verified directory; if the replacement is a symlink,
     * unlinkat removes the link object and never touches its target. Leaf
     * deletion is therefore DIRECTORY bound, not object bound -- see the
     * guarantee table at the top of this header. */
    char name[SR_CD_NAME_MAX];
    memcpy(name, leaf, strlen(leaf) + 1u);
    if (sr_cd__at_unlinkat(dir_fd, name, 0) != 0) st = sr_cd__at_unlink_fail(dir_fd, name);
    close(dir_fd);
    return st;
}

/* Create exactly one root-relative directory. Parent components must already
 * exist; each is walked through the retained root descriptor and O_NOFOLLOW,
 * so sceIoMkdir cannot create through a guest-planted link. */
static inline sr_cd_status sr_cd_mkdir_leaf(const sr_cd_root *root, const char *rel) {
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)))
        return SR_CD_INVALID_PATH;

    int parent_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (st != SR_CD_OK) return st;
    /* An existing name that differs only in case makes mkdirat answer EEXIST below. */
    if (!sr_cd__at_find(parent_fd, leaf) && errno != ENOENT) {
        close(parent_fd);
        return SR_CD_IO_ERROR;
    }
    if (mkdirat(parent_fd, leaf, 0777) == 0) {
        close(parent_fd);
        return SR_CD_OK;
    }

    if (errno == EEXIST) {
        struct stat info;
        if (fstatat(parent_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            st = sr_cd__at_open_fail();
        } else if (S_ISLNK(info.st_mode)) {
            st = SR_CD_NOT_CONTAINED;
        } else {
            st = SR_CD_ALREADY_EXISTS;
        }
    } else {
        st = sr_cd__at_open_fail();
    }
    close(parent_fd);
    return st;
}

/* Rename one regular file between root-relative paths. Both parent walks are
 * descriptor-relative; fstatat with AT_SYMLINK_NOFOLLOW rejects pre-existing
 * links, directories, and special files before renameat. renameat itself never
 * follows either final component, so even a replacement race cannot redirect
 * the operation outside the two bound parents. POSIX does not offer an
 * object-bound rename, so this extension claims containment, not child identity.
 * With replace == 0 an existing destination of any type is refused with
 * SR_CD_ALREADY_EXISTS (savedata's commit renames, #1387). POSIX has no portable
 * no-replace rename (renameat2 is Linux-only), so this checks and then renames:
 * the caller must exclude other writers of the directory for the duration
 * (savedata holds its root lock, sr_cd_lock_dir, and runs on the one guest
 * thread). sr_cd_rename_file, below, is the replacing form. */
static inline sr_cd_status sr_cd_rename_file_ex(const sr_cd_root *root, const char *old_rel,
                                                const char *new_rel, int replace) {
    char old_parent_rel[SR_CD_REL_MAX], old_leaf[SR_CD_NAME_MAX];
    char new_parent_rel[SR_CD_REL_MAX], new_leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_split(old_rel, old_parent_rel, sizeof(old_parent_rel),
                         old_leaf, sizeof(old_leaf)) ||
        !sr_cd_rel_split(new_rel, new_parent_rel, sizeof(new_parent_rel),
                         new_leaf, sizeof(new_leaf)))
        return SR_CD_INVALID_PATH;

    int old_dir_fd = -1, new_dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, old_parent_rel, &old_dir_fd);
    if (st != SR_CD_OK) return st;
    st = sr_cd__at_walk(root->fd, new_parent_rel, &new_dir_fd);
    if (st != SR_CD_OK) {
        close(old_dir_fd);
        return st;
    }

    struct stat info;
    if (fstatat(old_dir_fd, old_leaf, &info, AT_SYMLINK_NOFOLLOW) != 0 &&
        !(sr_cd__at_respell(old_dir_fd, old_leaf) &&
          fstatat(old_dir_fd, old_leaf, &info, AT_SYMLINK_NOFOLLOW) == 0)) {
        st = sr_cd__at_open_fail();
        goto done;
    }
    if (S_ISLNK(info.st_mode)) {
        st = SR_CD_NOT_CONTAINED;
        goto done;
    }
    if (S_ISDIR(info.st_mode)) {
        st = SR_CD_IS_DIRECTORY;
        goto done;
    }
    if (!S_ISREG(info.st_mode)) {
        st = SR_CD_NOT_CONTAINED;
        goto done;
    }

    /* Only a replacing rename can change the spelling of the source itself. */
    char taken[SR_CD_NAME_MAX];
    struct stat old_dir, new_dir;
    if (fstat(old_dir_fd, &old_dir) != 0 || fstat(new_dir_fd, &new_dir) != 0) {
        st = SR_CD_IO_ERROR;
        goto done;
    }
    memcpy(taken, new_leaf, strlen(new_leaf) + 1u);
    if (!sr_cd__at_find(new_dir_fd, taken)) {
        if (errno != ENOENT) {
            st = SR_CD_IO_ERROR;
            goto done;
        }
    } else if (!replace || strcmp(taken, old_leaf) != 0 || old_dir.st_dev != new_dir.st_dev ||
               old_dir.st_ino != new_dir.st_ino) {
        memcpy(new_leaf, taken, strlen(taken) + 1u);
    }

    if (fstatat(new_dir_fd, new_leaf, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!replace) {
            st = SR_CD_ALREADY_EXISTS;
            goto done;
        }
        if (S_ISLNK(info.st_mode)) {
            st = SR_CD_NOT_CONTAINED;
            goto done;
        }
        if (S_ISDIR(info.st_mode)) {
            st = SR_CD_IS_DIRECTORY;
            goto done;
        }
        if (!S_ISREG(info.st_mode)) {
            st = SR_CD_NOT_CONTAINED;
            goto done;
        }
    } else if (errno != ENOENT) {
        st = sr_cd__at_open_fail();
        goto done;
    }

    if (renameat(old_dir_fd, old_leaf, new_dir_fd, new_leaf) == 0) {
        st = SR_CD_OK;
    } else {
        switch (errno) {
            case ENOENT: st = SR_CD_NOT_FOUND; break;
            case EISDIR: st = SR_CD_IS_DIRECTORY; break;
            case ELOOP:
            case ENOTDIR: st = SR_CD_NOT_CONTAINED; break;
            default: st = SR_CD_IO_ERROR; break;
        }
    }

done:
    close(new_dir_fd);
    close(old_dir_fd);
    return st;
}

static inline sr_cd_status sr_cd_rename_file(const sr_cd_root *root,
                                             const char *old_rel,
                                             const char *new_rel) {
    return sr_cd_rename_file_ex(root, old_rel, new_rel, 1);
}

/* Give one file or directory another name inside the parent it is in, open files and all. This is
 * what a PSP's sceIoRename does (PSP-HLE-IO-NAMES-001 io-rename-*): only the last part of a new name
 * counts, so there is no destination directory and no way to move a folder into itself. A name an
 * entry of that parent already has, in any case and its own name included, is SR_CD_ALREADY_EXISTS;
 * a source that is not there is SR_CD_NOT_FOUND first. Checked and then renamed, as above. */
static inline sr_cd_status sr_cd_rename_leaf(const sr_cd_root *root, const char *rel,
                                             const char *new_name) {
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX], taken[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)) ||
        !new_name || !sr_cd_name_is_acceptable(new_name, strlen(new_name)))
        return SR_CD_INVALID_PATH;
    int parent_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (st != SR_CD_OK) return st;
    struct stat info;
    memcpy(taken, new_name, strlen(new_name) + 1u);
    if (fstatat(parent_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) != 0 &&
        !(sr_cd__at_respell(parent_fd, leaf) &&
          fstatat(parent_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) == 0))
        st = sr_cd__at_open_fail();
    else if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) st = SR_CD_NOT_CONTAINED; /* a link too */
    else if (sr_cd__at_find(parent_fd, taken)) st = SR_CD_ALREADY_EXISTS;
    else if (errno != ENOENT) st = SR_CD_IO_ERROR;
    /* The host's own rule too: a drive that ignores case beyond ASCII would replace that file. */
    else if (fstatat(parent_fd, new_name, &info, AT_SYMLINK_NOFOLLOW) == 0) st = SR_CD_ALREADY_EXISTS;
    else if (errno != ENOENT) st = sr_cd__at_open_fail();
    else if (renameat(parent_fd, leaf, parent_fd, new_name) != 0) st = sr_cd__at_open_fail();
    close(parent_fd);
    return st;
}

/* Ask the host to make a root-relative directory's entries durable (fsync on its descriptor,
 * walked like every other operation). Savedata calls it between the steps of its commit so a
 * rename is on disk before the next step depends on it (#1387). */
static inline sr_cd_status sr_cd_sync_dir(const sr_cd_root *root, const char *rel) {
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!rel || (rel[0] && !sr_cd_rel_is_acceptable(rel))) return SR_CD_INVALID_PATH;
    int dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, rel, &dir_fd);
    if (st != SR_CD_OK) return st;
    if (fsync(dir_fd) != 0) st = SR_CD_IO_ERROR;
    close(dir_fd);
    return st;
}

/* Exclusive, non-blocking lock on a root-relative directory, held until sr_cd_unlock_dir: an
 * flock on the directory's own descriptor. It belongs to the open file description, so no lock
 * file exists to be unlinked or raced, and two openers in one process exclude each other too.
 * flock is BSD, not POSIX.1-2008, but every POSIX host this runtime targets (Linux, the BSDs,
 * macOS, Android) has it. Busy: SR_CD_IO_ERROR with errno EWOULDBLOCK. A file system that
 * offers no locks at all (ENOLCK, ENOSYS, EOPNOTSUPP, EINVAL from some network and FUSE file
 * systems): SR_CD_UNSUPPORTED_HOST, so the caller can say so instead of reporting "busy". */
static inline sr_cd_status sr_cd_lock_dir(const sr_cd_root *root, const char *rel, int *fd_out) {
    if (!fd_out) return SR_CD_INVALID_PATH;
    *fd_out = -1;
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!rel || (rel[0] && !sr_cd_rel_is_acceptable(rel))) return SR_CD_INVALID_PATH;
    int dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, rel, &dir_fd);
    if (st != SR_CD_OK) return st;
    if (flock(dir_fd, LOCK_EX | LOCK_NB) != 0) {
        int err = errno;
        close(dir_fd);
        errno = err == EAGAIN ? EWOULDBLOCK : err;
        if (err == ENOLCK || err == ENOSYS || err == EOPNOTSUPP || err == EINVAL)
            return SR_CD_UNSUPPORTED_HOST;
        return SR_CD_IO_ERROR;
    }
    *fd_out = dir_fd;
    return SR_CD_OK;
}

static inline void sr_cd_unlock_dir(int fd) {
    if (fd >= 0) close(fd);   /* closing the description releases the flock */
}

/* sceIoRemove names regular files only. Unlike the savedata delete_leaf
 * contract, a guest-planted symlink is refused and left in place. The no-follow
 * type check ensures its target is never opened; unlinkat remains relative to
 * the verified parent descriptor. */
static inline sr_cd_status sr_cd_delete_file_ex(const sr_cd_root *root, const char *rel,
                                                 int respect_read_only) {
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)))
        return SR_CD_INVALID_PATH;

    int parent_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (st != SR_CD_OK) return st;
    struct stat info;
    if (fstatat(parent_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) != 0 &&
        !(sr_cd__at_respell(parent_fd, leaf) &&
          fstatat(parent_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) == 0)) {
        st = sr_cd__at_open_fail();
    } else if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) {
        st = S_ISDIR(info.st_mode) ? SR_CD_IS_DIRECTORY : SR_CD_NOT_CONTAINED;
    } else if (respect_read_only && !(info.st_mode & 0222)) {
        st = SR_CD_READ_ONLY;
    } else if (unlinkat(parent_fd, leaf, 0) != 0) {
        st = sr_cd__at_unlink_fail(parent_fd, leaf);
    }
    close(parent_fd);
    return st;
}

static inline sr_cd_status sr_cd_delete_file(const sr_cd_root *root, const char *rel) {
    return sr_cd_delete_file_ex(root, rel, 0);
}

/* ROOT BINDING and OBJECT IDENTITY on this backend.
 *
 * Root binding: the root is bound as a DESCRIPTOR, so it follows the inode
 * rather than the configured name. Windows binds the canonical name instead.
 * Both are defensible and neither escapes an operator-configured root; root
 * containment is platform-defined by design. This is a SEPARATE contract from
 * the child-object identity discussed next.
 *
 * Object identity: NOT guaranteed, and deliberately not claimed.
 *
 * POSIX.1-2008 offers no way to remove a directory by descriptor and no atomic
 * compare-and-remove: unlinkat(AT_REMOVEDIR) and renameat are both name
 * addressed. Staging the target under a private name first does not help,
 * because the rename that would move it is itself name addressed. Exact
 * object-bound directory removal is therefore not expressible portably, and the
 * SR_CD_GUARANTEE_DIR_OBJECT_BOUND bit is correspondingly absent here.
 *
 * What IS implemented is detection with a fail-closed response. The target's
 * (st_dev, st_ino) is bound from the verified descriptor before the drain and
 * re-confirmed through a freshly opened descriptor immediately before removal.
 * If the name has stopped resolving to the bound object the operation returns
 * SR_CD_IDENTITY_CHANGED having removed NOTHING: a detected replacement is
 * never deleted.
 *
 * RESIDUAL WINDOW, stated exactly rather than papered over: a substitution
 * performed between the confirmation and the unlinkat is undetectable by
 * construction. Its blast radius is bounded on three sides -- the substitute
 * must live inside the bound root (the parent descriptor is verified), it must
 * be a directory (AT_REMOVEDIR), and it must be EMPTY (a non-empty directory
 * fails with ENOTEMPTY). So the worst case is removal of an empty in-root
 * directory that the actor deliberately placed at that exact name inside that
 * window. Closing this residual needs a primitive POSIX.1-2008 does not have; a
 * stronger backend may be added later behind a capability bit, and savedata
 * semantics will not change when it is. */
static inline sr_cd_status sr_cd_delete_dir_shallow(const sr_cd_root *root, const char *rel) {
    char parent_rel[SR_CD_REL_MAX], last[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel)) return SR_CD_INVALID_PATH;
    if (!sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), last, sizeof(last)))
        return SR_CD_INVALID_PATH;

    int parent_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (st != SR_CD_OK) return st;

    int dir_fd = sr_cd__at_enter_dir(parent_fd, last); /* `last` is the host's spelling now */
    if (dir_fd < 0) {
        st = sr_cd__at_open_fail();
        close(parent_fd);
        return st;
    }
    /* Bind the identity of the object about to be emptied, from the verified
     * descriptor itself -- not from a name. */
    struct stat bound;
    if (fstat(dir_fd, &bound) != 0) {
        close(dir_fd);
        close(parent_fd);
        return SR_CD_IO_ERROR;
    }

    int saw_dir = 0, saw_err = 0;
    for (int pass = 0; pass < SR_CD_MAX_PASSES; pass++) {
        /* A FRESH open description per pass, anchored on dir_fd itself. dup()
         * would share the directory read offset with the previous pass, so the
         * second pass would resume mid-stream and a directory larger than one
         * batch would never fully drain. "." relative to dir_fd cannot be
         * redirected, so this stays anchored. */
        int enum_fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (enum_fd < 0) { saw_err = 1; break; }
        DIR *d = fdopendir(enum_fd);
        if (!d) { close(enum_fd); saw_err = 1; break; }
        char names[SR_CD_BATCH][SR_CD_NAME_MAX];
        size_t n = 0;
        struct dirent *de;
        while (n < SR_CD_BATCH && (de = readdir(d)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            size_t len = strlen(de->d_name);
            /* An entry this seam may not name is left in place; the
             * AT_REMOVEDIR below then fails closed rather than the tree
             * half-vanishing. */
            if (len >= SR_CD_NAME_MAX || !sr_cd_entry_name_is_acceptable(de->d_name, len)) {
                saw_err = 1;
                continue;
            }
            memcpy(names[n], de->d_name, len + 1u);
            n++;
        }
        closedir(d);
        if (n == 0) break;
        size_t progressed = 0;
        for (size_t i = 0; i < n; i++) {
            if (unlinkat(dir_fd, names[i], 0) == 0) { progressed++; continue; }
            sr_cd_status why = sr_cd__at_unlink_fail(dir_fd, names[i]);
            if (why == SR_CD_NOT_FOUND) { progressed++; continue; }
            if (why == SR_CD_IS_DIRECTORY) saw_dir = 1;
            saw_err = 1;
        }
        if (progressed == 0) break;
    }
    close(dir_fd);

    sr_cd__hook_fire(SR_CD_HOOK_AFTER_DRAIN);

    /* Re-confirm that `last` STILL names the object that was just emptied. A
     * replacement present at this point is detected here and nothing is
     * removed. This is not a type probe feeding a by-name delete: it compares
     * the identity of an OPEN descriptor against an identity bound from another
     * OPEN descriptor, and its only outcome on mismatch is refusal. */
    int confirm_fd = sr_cd__at_open_dir(parent_fd, last);
    if (confirm_fd < 0) {
        /* The name no longer opens as a directory at all: either it is gone, or
         * something else has taken its place. Either way, remove nothing. */
        st = sr_cd__at_open_fail();
        close(parent_fd);
        return st == SR_CD_NOT_FOUND ? SR_CD_NOT_FOUND : SR_CD_IDENTITY_CHANGED;
    }
    struct stat now;
    int same = fstat(confirm_fd, &now) == 0 && now.st_dev == bound.st_dev &&
               now.st_ino == bound.st_ino;
    close(confirm_fd);
    if (!same) {
        close(parent_fd);
        return SR_CD_IDENTITY_CHANGED;
    }

    sr_cd__hook_fire(SR_CD_HOOK_AFTER_CONFIRM);

    /* The save directory is removed relative to its VERIFIED parent descriptor,
     * so the removal cannot be redirected by a rename of any ancestor path. */
    sr_cd_status final_st = SR_CD_OK;
    if (unlinkat(parent_fd, last, AT_REMOVEDIR) != 0) {
        switch (errno) {
            case ENOENT: final_st = SR_CD_NOT_FOUND; break;
            case ENOTEMPTY:
#if defined(EEXIST)
            case EEXIST:
#endif
                final_st = SR_CD_NOT_EMPTY; break;
            case ENOTDIR: final_st = SR_CD_NOT_CONTAINED; break;
            default: final_st = SR_CD_IO_ERROR; break;
        }
    }
    close(parent_fd);

    if (saw_dir) return SR_CD_IS_DIRECTORY;
    if (final_st != SR_CD_OK) return final_st;
    return saw_err ? SR_CD_IO_ERROR : SR_CD_OK;
}

/* Remove one empty directory by acting first: the removal is issued with
 * unlinkat(AT_REMOVEDIR) relative to the verified parent descriptor and the
 * kernel's refusal is classified afterwards, so no probe ever selects the
 * victim. A link or a non-directory cannot satisfy AT_REMOVEDIR -- the kernel
 * leaves it in place and this reports the refusal having removed nothing. */
static inline sr_cd_status sr_cd_remove_dir_empty(const sr_cd_root *root,
                                                   const char *rel) {
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel) ||
        !sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)))
        return SR_CD_INVALID_PATH;

    int parent_fd = -1;
    sr_cd_status status = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (status != SR_CD_OK) return status;
    if (sr_cd__at_unlinkat(parent_fd, leaf, AT_REMOVEDIR) == 0) {
        status = SR_CD_OK;
    } else {
        switch (errno) {
            case ENOENT: status = SR_CD_NOT_FOUND; break;
            case ENOTEMPTY:
#if defined(EEXIST)
            case EEXIST:
#endif
                status = SR_CD_NOT_EMPTY; break;
            case ENOTDIR: status = SR_CD_NOT_A_DIRECTORY; break;
            case ELOOP: status = SR_CD_NOT_CONTAINED; break;
            default: status = SR_CD_IO_ERROR; break;
        }
    }
    close(parent_fd);
    return status;
}

static inline sr_cd_status sr_cd_chstat(const sr_cd_root *root, const char *rel,
                                        const sr_cd_changes *change) {
    uint32_t mode = change->mode;
    char parent_rel[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    if (!root || root->fd < 0) return SR_CD_NOT_CONTAINED;
    if (!sr_cd_rel_is_acceptable(rel) ||
        !sr_cd_rel_split(rel, parent_rel, sizeof(parent_rel), leaf, sizeof(leaf)))
        return SR_CD_INVALID_PATH;
    int parent_fd = -1;
    sr_cd_status status = sr_cd__at_walk(root->fd, parent_rel, &parent_fd);
    if (status != SR_CD_OK) return status;
    /* The target is opened before anything is decided about it, relative to
     * the verified parent descriptor with O_NOFOLLOW, so a planted link fails
     * the open itself and is never followed. O_NONBLOCK keeps a planted FIFO
     * from turning the open into a wait; such objects are refused from the
     * descriptor below. A mode without read permission defeats O_RDONLY, so
     * fall back to O_WRONLY before giving up: neither open follows a link.
     * The directory test names S_IFMT/S_IFDIR directly so the post-refusal
     * type diagnosis above stays the only one of its kind. */
    int fd = openat(parent_fd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && sr_cd__at_respell(parent_fd, leaf))
        fd = openat(parent_fd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno == EACCES)
        fd = openat(parent_fd, leaf, O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        status = sr_cd__at_open_fail();
        close(parent_fd);
        return status;
    }
    struct stat info;
    if (fstat(fd, &info) != 0) {
        close(fd);
        close(parent_fd);
        return SR_CD_IO_ERROR;
    }
    int is_reg = S_ISREG(info.st_mode);
    int is_dir = (info.st_mode & S_IFMT) == S_IFDIR;
    if ((!is_reg && !is_dir) || (is_reg && info.st_nlink != 1)) {
        status = SR_CD_NOT_CONTAINED;
    } else {
        mode_t original = info.st_mode & 07777;
        mode_t next = original;
        uint32_t type = mode & 0x0000f000u;
        if ((type == 0x00002000u && !is_reg) ||
            (type == 0x00001000u && !is_dir) ||
            (type != 0u && type != 0x00002000u && type != 0x00001000u)) {
            status = SR_CD_INVALID_PATH;
        } else if (change->fields & (SR_CD_MODE | SR_CD_ATTR)) {
            /* A Memory Stick (FAT) entry has one permission: the read-only
             * attribute. Model only that, as the Windows backend does: any guest
             * write bit (0222) makes the entry owner-writable, none clears every
             * host write bit. The owner keeps read, and search on a directory,
             * so a guest mode such as 0444 cannot lock the host out of a save
             * folder or file the PSP itself would still read. */
            if (mode & 0222u) next |= S_IWUSR;
            else next &= (mode_t)~(S_IWUSR | S_IWGRP | S_IWOTH);
            next |= S_IRUSR;
            if (is_dir) next |= S_IXUSR;
        }
        mode_t active = original;
#if defined(__linux__)
        /* User attributes need owner write access even when the file stays read-only. */
        if (status == SR_CD_OK && !(original & S_IWUSR) &&
            (change->fields & (SR_CD_ATTR | SR_CD_CREATED_TIME))) {
            if (fchmod(fd, original | S_IWUSR) != 0) status = SR_CD_IO_ERROR;
            else active |= S_IWUSR;
        }
        if (status == SR_CD_OK && (change->fields & SR_CD_ATTR)) {
            const uint8_t hidden = 1;
            if (change->attr & 2u) {
                if (fsetxattr(fd, SR_CD_HIDDEN, &hidden, sizeof(hidden), 0)) status = SR_CD_IO_ERROR;
            } else if (fremovexattr(fd, SR_CD_HIDDEN) && errno != ENODATA && errno != ENOTSUP) {
                status = SR_CD_IO_ERROR;
            }
        }
        if (status == SR_CD_OK && (change->fields & SR_CD_CREATED_TIME) &&
            fsetxattr(fd, SR_CD_CREATED, &change->created, sizeof(change->created), 0))
            status = SR_CD_IO_ERROR;
#else
        if (status == SR_CD_OK && ((change->fields & SR_CD_CREATED_TIME) || (change->attr & 2u)))
            status = SR_CD_UNSUPPORTED_HOST;
#endif
        if (status == SR_CD_OK && (change->fields & SR_CD_MODIFIED_TIME)) {
            struct timespec times[2] = {{0, UTIME_OMIT}, {(time_t)change->modified, 0}};
            if ((int64_t)times[1].tv_sec != change->modified || futimens(fd, times) != 0)
                status = SR_CD_IO_ERROR;
        }
        mode_t final_mode = status == SR_CD_OK ? next : original;
        if (active != final_mode && fchmod(fd, final_mode) != 0)
            status = SR_CD_IO_ERROR;
    }
    close(fd);
    close(parent_fd);
    return status;
}

#elif defined(SR_CD_BACKEND_3DS)

/* SDMC is the ARM11 FAT archive. Its namespace has files and directories,
 * with no link or mount objects. Every pathname below is absolute on SDMC,
 * generated from the title root plus checked, root-relative components.
 * On FAT this bounds a rename race to that namespace. Like POSIX, this
 * backend does not promise object-bound directory removal. The PC fixture
 * rejects links in its stand-in filesystem, which does support those objects. */
static inline int sr_cd_component_is_host_ok(const char *s, size_t len) {
    if (!s || !len || s[len - 1] == '.' || s[len - 1] == ' ' ||
        sr_vfs_is_dos_device_name(s, len)) return 0;
    for (size_t i = 0; i < len; ++i)
        if ((unsigned char)s[i] < 32 || strchr("<>:\"\\|?*", s[i])) return 0;
    return 1;
}

static inline sr_cd_status sr_cd__fat_errno(void) {
    switch (errno) {
    case ENOENT: return SR_CD_NOT_FOUND;
    case EEXIST: return SR_CD_ALREADY_EXISTS;
    case EISDIR: return SR_CD_IS_DIRECTORY;
    case ENOTDIR: return SR_CD_NOT_A_DIRECTORY;
    case ENOTEMPTY: return SR_CD_NOT_EMPTY;
    case EINVAL: return SR_CD_INVALID_PATH;
    default: return SR_CD_IO_ERROR;
    }
}

static inline sr_cd_status sr_cd__fat_inspect(const char *path, struct stat *info) {
#ifdef SR_CD_TEST_FAT
    if (lstat(path, info) != 0) return sr_cd__fat_errno();
#else
    if (stat(path, info) != 0) return sr_cd__fat_errno();
#endif
    if (!S_ISDIR(info->st_mode) && !S_ISREG(info->st_mode)) return SR_CD_NOT_CONTAINED;
    return SR_CD_OK;
}

static inline sr_cd_status sr_cd__fat_path(const sr_cd_root *root, const char *rel,
                                          char path[SR_CD_HOST_PATH_MAX]) {
    if (!root || !root->path[0]) return SR_CD_NOT_CONTAINED;
    if (!rel || (*rel && !sr_cd_rel_is_acceptable(rel))) return SR_CD_INVALID_PATH;
    int n = snprintf(path, SR_CD_HOST_PATH_MAX, "%s%s%s", root->path, *rel ? "/" : "", rel);
    if (n < 0 || n >= SR_CD_HOST_PATH_MAX) return SR_CD_INVALID_PATH;
#ifdef SR_CD_TEST_FAT
    for (char *p = path + strlen(root->path); *p; ++p) {
        if (*p != '/') continue;
        struct stat info;
        *p = '\0';
        sr_cd_status st = sr_cd__fat_inspect(path, &info);
        *p = '/';
        if (st != SR_CD_OK) return st;
        if (!S_ISDIR(info.st_mode)) return SR_CD_NOT_A_DIRECTORY;
    }
#endif
    return SR_CD_OK;
}

static inline sr_cd_status sr_cd__fat_mkdir(const char *path) {
    if (mkdir(path, 0777) == 0) return SR_CD_OK;
    if (errno != EEXIST) return sr_cd__fat_errno();
    struct stat info;
    sr_cd_status st = sr_cd__fat_inspect(path, &info);
    if (st != SR_CD_OK) return st;
    return S_ISDIR(info.st_mode) ? SR_CD_ALREADY_EXISTS : SR_CD_NOT_A_DIRECTORY;
}

/* Make the title's Memory Stick folder, and any folder above it, when the card
 * has none yet: the PC creates its Memory Stick folder before the first Memory
 * Stick operation, and a fresh SD card must answer the same way. On the console
 * only the configured sdmc: root is accepted. The PC fixture creates the
 * missing components of its stand-in root. */
static inline sr_cd_status sr_cd_fat_ensure_root(const char *path) {
    if (!path || !*path || strlen(path) >= SR_CD_HOST_PATH_MAX) return SR_CD_INVALID_PATH;
#ifdef SR_CD_FAT
    if (strcmp(path, sr_ms0_root()) || *path != '/' || !sr_cd_rel_is_acceptable(path + 1))
        return SR_CD_INVALID_PATH;
    const size_t first = 1u;
#elif !defined(SR_CD_TEST_FAT)
    if (strcmp(path, sr_ms0_root()) != 0 || !sr_cd_rel_is_acceptable(path + sizeof("sdmc:/") - 1u))
        return SR_CD_INVALID_PATH;
    const size_t first = sizeof("sdmc:/") - 1u;
#else
    const size_t first = path[0] == '/' ? 1u : 0u;
#endif
    struct stat info;
    sr_cd_status st = sr_cd__fat_inspect(path, &info);
    if (st == SR_CD_NOT_FOUND) {
        char directory[SR_CD_HOST_PATH_MAX];
        strcpy(directory, path);
        for (char *p = directory + first; ; ++p) {
            if (*p != '/' && *p != '\0') continue;
            char end = *p;
            *p = '\0';
            if (mkdir(directory, 0777) != 0 && errno != EEXIST) return sr_cd__fat_errno();
            *p = end;
            if (!end) break;
        }
        st = sr_cd__fat_inspect(path, &info);
    }
    if (st != SR_CD_OK) return st;
    return S_ISDIR(info.st_mode) ? SR_CD_OK : SR_CD_NOT_A_DIRECTORY;
}

static inline sr_cd_status sr_cd_root_open(const char *path, sr_cd_root *out) {
    if (!out) return SR_CD_INVALID_PATH;
    out->path[0] = '\0';
    if (!path || !*path || strlen(path) >= sizeof(out->path)) return SR_CD_INVALID_PATH;
    sr_cd_status st = sr_cd_fat_ensure_root(path);
    if (st != SR_CD_OK) return st;
    strcpy(out->path, path);
    return SR_CD_OK;
}

static inline void sr_cd_root_close(sr_cd_root *root) { if (root) root->path[0] = '\0'; }

static inline sr_cd_status sr_cd_fat_stat(const sr_cd_root *root, const char *rel, struct stat *info) {
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, rel, path);
    return st == SR_CD_OK ? sr_cd__fat_inspect(path, info) : st;
}

static inline sr_cd_status sr_cd_dir_is_contained(const sr_cd_root *root, const char *rel) {
    struct stat info;
    sr_cd_status st = sr_cd_fat_stat(root, rel, &info);
    if (st != SR_CD_OK) return st;
    return S_ISDIR(info.st_mode) ? SR_CD_OK : SR_CD_NOT_A_DIRECTORY;
}

#ifdef SR_CD_FAT
static inline sr_cd_status sr_cd_sync_dir(const sr_cd_root *root, const char *rel) {
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd_dir_is_contained(root, rel);
    if (st != SR_CD_OK) return st;
    st = sr_cd__fat_path(root, rel, path);
    if (st != SR_CD_OK) return st;
    return sr_cd_fat_commit(path) == 0 ? SR_CD_OK : SR_CD_IO_ERROR;
}
#endif

static inline sr_cd_status sr_cd_fat_opendir(const sr_cd_root *root, const char *rel, DIR **out) {
    *out = NULL;
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, rel, path);
    if (st != SR_CD_OK) return st;
#ifdef SR_CD_TEST_FAT
    st = sr_cd_dir_is_contained(root, rel);
    if (st != SR_CD_OK) return st;
#endif
    *out = opendir(path);
    return *out ? SR_CD_OK : sr_cd__fat_errno();
}

static inline sr_cd_status sr_cd_fat_space(const sr_cd_root *root, struct statvfs *info) {
    if (!root || !root->path[0]) return SR_CD_NOT_CONTAINED;
    return statvfs(root->path, info) == 0 ? SR_CD_OK : sr_cd__fat_errno();
}

static inline sr_cd_status sr_cd_mkdir_leaf(const sr_cd_root *root, const char *rel) {
    if (!rel || !*rel) return SR_CD_INVALID_PATH;
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, rel, path);
    return st == SR_CD_OK ? sr_cd__fat_mkdir(path) : st;
}

static inline sr_cd_status sr_cd_mkdirs(const sr_cd_root *root, const char *rel) {
    if (!sr_cd_rel_is_acceptable(rel)) return SR_CD_INVALID_PATH;
    char part[SR_CD_REL_MAX];
    strcpy(part, rel);
    for (char *p = part; ; ++p) {
        if (*p != '/' && *p != '\0') continue;
        char end = *p;
        *p = '\0';
        sr_cd_status st = sr_cd_mkdir_leaf(root, part);
        *p = end;
        if (st != SR_CD_OK && st != SR_CD_ALREADY_EXISTS) return st;
        if (!end) return SR_CD_OK;
    }
}

static inline sr_cd_status sr_cd__fat_leaf_rel(const char *parent, const char *leaf,
                                              char rel[SR_CD_REL_MAX]) {
    if (!parent || !leaf || !sr_cd_name_is_acceptable(leaf, strlen(leaf)) ||
        (*parent && !sr_cd_rel_is_acceptable(parent))) return SR_CD_INVALID_PATH;
    int n = snprintf(rel, SR_CD_REL_MAX, "%s%s%s", parent, *parent ? "/" : "", leaf);
    return n > 0 && n < SR_CD_REL_MAX ? SR_CD_OK : SR_CD_INVALID_PATH;
}

static inline sr_cd_status sr_cd_open_file(const sr_cd_root *root, const char *parent,
                                         const char *leaf, sr_cd_file_mode mode, FILE **out) {
    if (!out) return SR_CD_INVALID_PATH;
    *out = NULL;
    char rel[SR_CD_REL_MAX], path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_leaf_rel(parent, leaf, rel);
    if (st != SR_CD_OK) return st;
    sr_cd__hook_fire(SR_CD_HOOK_BEFORE_FILE_OPEN);
    st = sr_cd__fat_path(root, rel, path);
    if (st != SR_CD_OK) return st;

    const char *stdio_mode;
    int flags;
    switch (mode) {
    case SR_CD_FILE_READ: flags = O_RDONLY; stdio_mode = "rb"; break;
    case SR_CD_FILE_READ_WRITE: flags = O_RDWR; stdio_mode = "r+b"; break;
    case SR_CD_FILE_WRITE_TRUNCATE: flags = O_WRONLY | O_CREAT; stdio_mode = "wb"; break;
    case SR_CD_FILE_READ_WRITE_TRUNCATE: flags = O_RDWR | O_CREAT; stdio_mode = "w+b"; break;
    case SR_CD_FILE_READ_WRITE_APPEND: flags = O_RDWR | O_CREAT | O_APPEND; stdio_mode = "a+b"; break;
    case SR_CD_FILE_READ_WRITE_EXISTING_TRUNCATE: flags = O_RDWR; stdio_mode = "w+b"; break;
    case SR_CD_FILE_READ_WRITE_EXISTING_APPEND: flags = O_RDWR | O_APPEND; stdio_mode = "a+b"; break;
    case SR_CD_FILE_READ_WRITE_NEW: flags = O_RDWR | O_CREAT | O_EXCL; stdio_mode = "w+b"; break;
    case SR_CD_FILE_READ_WRITE_NEW_APPEND: flags = O_RDWR | O_CREAT | O_EXCL | O_APPEND; stdio_mode = "a+b"; break;
    default: return SR_CD_INVALID_PATH;
    }
#ifdef SR_CD_TEST_FAT
    flags |= O_NOFOLLOW | O_NONBLOCK;
#endif
    int fd = open(path, flags, 0666);
    if (fd < 0) {
        if (errno == ELOOP) return SR_CD_NOT_CONTAINED;
        sr_cd_status failure = sr_cd__fat_errno();
        /* The SD archive can return an unclassified error for an exclusive
         * create collision. Probe only after refusal and never open or
         * truncate the existing path to classify it. */
        if ((flags & O_EXCL) && failure == SR_CD_IO_ERROR) {
            struct stat existing;
            if (sr_cd__fat_inspect(path, &existing) == SR_CD_OK) return SR_CD_ALREADY_EXISTS;
        }
        return failure;
    }
    struct stat info;
    if (fstat(fd, &info) != 0) st = sr_cd__fat_errno();
    else if (S_ISDIR(info.st_mode)) st = SR_CD_IS_DIRECTORY;
    else if (!S_ISREG(info.st_mode) || (mode != SR_CD_FILE_READ && info.st_nlink != 1))
        st = SR_CD_NOT_CONTAINED;
    else if ((mode == SR_CD_FILE_WRITE_TRUNCATE || mode == SR_CD_FILE_READ_WRITE_TRUNCATE ||
              mode == SR_CD_FILE_READ_WRITE_EXISTING_TRUNCATE) && ftruncate(fd, 0) != 0)
        st = sr_cd__fat_errno();
    else if (!(*out = fdopen(fd, stdio_mode))) st = sr_cd__fat_errno();
    if (st != SR_CD_OK) close(fd);
    return st;
}

static inline sr_cd_status sr_cd_delete_file(const sr_cd_root *root, const char *rel) {
    if (!rel || !*rel) return SR_CD_INVALID_PATH;
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, rel, path);
    if (st != SR_CD_OK) return st;
    struct stat info;
    st = sr_cd__fat_inspect(path, &info);
    if (st != SR_CD_OK) return st;
    if (S_ISDIR(info.st_mode)) return SR_CD_IS_DIRECTORY;
    return unlink(path) == 0 ? SR_CD_OK : sr_cd__fat_errno();
}

static inline sr_cd_status sr_cd_delete_leaf(const sr_cd_root *root, const char *rel_dir,
                                             const char *leaf) {
    if (!sr_cd_rel_is_acceptable(rel_dir)) return SR_CD_INVALID_PATH;
    char rel[SR_CD_REL_MAX];
    sr_cd_status st = sr_cd__fat_leaf_rel(rel_dir, leaf, rel);
    return st == SR_CD_OK ? sr_cd_delete_file(root, rel) : st;
}

static inline sr_cd_status sr_cd_remove_dir_empty(const sr_cd_root *root, const char *rel) {
    if (!rel || !*rel) return SR_CD_INVALID_PATH;
    char path[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, rel, path);
    if (st != SR_CD_OK) return st;
    if (rmdir(path) == 0) return SR_CD_OK;
    st = sr_cd__fat_errno();
    if (st != SR_CD_NOT_FOUND && st != SR_CD_IO_ERROR) return st;
    /* FS can map a nonempty-directory refusal to ENOENT. Classify an
     * observable child only after refusal, without deleting anything here. */
    DIR *dir = NULL;
    sr_cd_status open = sr_cd_fat_opendir(root, rel, &dir);
    if (open != SR_CD_OK) return open == SR_CD_NOT_A_DIRECTORY ? open : st;
    sr_cd_status observed = SR_CD_IO_ERROR;
    for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            observed = SR_CD_NOT_EMPTY;
            break;
        }
    }
    closedir(dir);
    return observed;
}

static inline sr_cd_status sr_cd_rename_file_ex(const sr_cd_root *root, const char *from,
                                               const char *to, int replace) {
    if (!from || !*from || !to || !*to) return SR_CD_INVALID_PATH;
    char src[SR_CD_HOST_PATH_MAX], dst[SR_CD_HOST_PATH_MAX];
    sr_cd_status st = sr_cd__fat_path(root, from, src);
    if (st != SR_CD_OK) return st;
    st = sr_cd__fat_path(root, to, dst);
    if (st != SR_CD_OK) return st;
    struct stat info;
    st = sr_cd__fat_inspect(src, &info);
    if (st != SR_CD_OK) return st;
    if (S_ISDIR(info.st_mode)) return SR_CD_IS_DIRECTORY;
    if (info.st_nlink != 1) return SR_CD_NOT_CONTAINED;
    if (!strcmp(src, dst)) return SR_CD_OK;
    st = sr_cd__fat_inspect(dst, &info);
    if (st == SR_CD_OK) {
        if (!replace) return SR_CD_ALREADY_EXISTS;
        if (S_ISDIR(info.st_mode)) return SR_CD_IS_DIRECTORY;
        if (info.st_nlink != 1) return SR_CD_NOT_CONTAINED;
#ifndef SR_CD_FAT
        /* FAT has no atomic replacing rename. The destination is removed and
         * then `from` is renamed. A stop between the two leaves `from` whole
         * at its own name and nothing at `to`: only the content the caller
         * asked to replace is gone, never the content moving there. */
        if (unlink(dst) != 0) return sr_cd__fat_errno();
#endif
    } else if (st != SR_CD_NOT_FOUND) {
        return st;
    }
#if defined(SR_CD_TEST_FAT) || defined(SR_CD_FAT)
    /* A port without replacing rename must refuse it, leaving the old file intact. */
    return rename(src, dst) == 0 ? SR_CD_OK : sr_cd__fat_errno();
#else
    uint16_t src16[SR_CD_HOST_PATH_MAX], dst16[SR_CD_HOST_PATH_MAX];
    ssize_t sn = utf8_to_utf16(src16, (const uint8_t *)src + 5, SR_CD_HOST_PATH_MAX - 1u);
    ssize_t dn = utf8_to_utf16(dst16, (const uint8_t *)dst + 5, SR_CD_HOST_PATH_MAX - 1u);
    if (sn < 0 || dn < 0 || sn >= SR_CD_HOST_PATH_MAX || dn >= SR_CD_HOST_PATH_MAX)
        return SR_CD_INVALID_PATH;
    src16[sn] = dst16[dn] = 0;
    FS_Archive sd;
    if (R_FAILED(FSUSER_OpenArchive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) return SR_CD_IO_ERROR;
    Result rc = FSUSER_RenameFile(sd, fsMakePath(PATH_UTF16, src16), sd, fsMakePath(PATH_UTF16, dst16));
    FSUSER_CloseArchive(sd);
    if (R_SUCCEEDED(rc)) return SR_CD_OK;
    return R_DESCRIPTION(rc) == RD_ALREADY_EXISTS ? SR_CD_ALREADY_EXISTS : SR_CD_IO_ERROR;
#endif
}

static inline sr_cd_status sr_cd_rename_file(const sr_cd_root *root, const char *src, const char *dst) {
    return sr_cd_rename_file_ex(root, src, dst, 0);
}

/* As the descriptor backend's, for a file; a folder is SR_CD_IS_DIRECTORY here. */
static inline sr_cd_status sr_cd_rename_leaf(const sr_cd_root *root, const char *rel, const char *new_name) {
    char to[SR_CD_REL_MAX], src[SR_CD_HOST_PATH_MAX];
    if (!rel || !*rel || !new_name || !sr_cd_name_is_acceptable(new_name, strlen(new_name)))
        return SR_CD_INVALID_PATH;
    const char *slash = strrchr(rel, '/');
    const int parent = slash ? (int)(slash - rel) + 1 : 0;
    const int length = snprintf(to, sizeof(to), "%.*s%s", parent, rel, new_name);
    if (length <= 0 || (size_t)length >= sizeof(to)) return SR_CD_INVALID_PATH;
    struct stat info;
    sr_cd_status st = sr_cd__fat_path(root, rel, src);
    if (st == SR_CD_OK) st = sr_cd__fat_inspect(src, &info);
    if (st != SR_CD_OK) return st;
    if (sr_cd__ascii_ci_equal(rel, to)) return SR_CD_ALREADY_EXISTS;   /* its own name, in any case */
    return sr_cd_rename_file_ex(root, rel, to, 0);
}

static inline sr_cd_status sr_cd_delete_dir_shallow(const sr_cd_root *root, const char *rel) {
    if (!rel || !*rel) return SR_CD_INVALID_PATH;
    DIR *dir = NULL;
    sr_cd_status st = sr_cd_fat_opendir(root, rel, &dir);
    if (st != SR_CD_OK) return st;
    char (*names)[SR_CD_NAME_MAX] = NULL;
    size_t count = 0, capacity = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) st = sr_cd__fat_errno(); break; }
        const size_t len = strlen(entry->d_name);
        if (!sr_cd_entry_name_is_acceptable(entry->d_name, len)) continue;
        if (count == capacity) {
            if (capacity > SIZE_MAX / sizeof(*names) / 2u) { st = SR_CD_IO_ERROR; break; }
            capacity = capacity ? capacity * 2u : SR_CD_BATCH;
            void *grown = realloc(names, capacity * sizeof(*names));
            if (!grown) { st = SR_CD_IO_ERROR; break; }
            names = grown;
        }
        memcpy(names[count++], entry->d_name, len + 1u);
    }
    if (closedir(dir) != 0) st = SR_CD_IO_ERROR;
    int nested = 0;
    for (size_t i = 0; st == SR_CD_OK && i < count; ++i) {
        sr_cd_status leaf = sr_cd_delete_leaf(root, rel, names[i]);
        if (leaf == SR_CD_IS_DIRECTORY) nested = 1;
        else if (leaf != SR_CD_OK && leaf != SR_CD_NOT_FOUND) st = leaf;
    }
    free(names);
    if (st != SR_CD_OK) return st;
    return nested ? SR_CD_IS_DIRECTORY : sr_cd_remove_dir_empty(root, rel);
}

static inline sr_cd_status sr_cd_chstat(const sr_cd_root *root, const char *rel,
                                        const sr_cd_changes *change) {
    (void)root; (void)rel; (void)change;
    return SR_CD_UNSUPPORTED_HOST;
}
/* ======================================================================== */
/* Fail-closed backend for hosts with no containment implementation yet.    */
/* Deliberately destroys nothing rather than offering a pathname fallback.  */
/* ======================================================================== */
#else

/* No host grammar can be honoured because no host operation will be performed.
 * Refusing every name keeps the layering honest: this backend accepts nothing. */
static inline int sr_cd_component_is_host_ok(const char *c, size_t len) {
    (void)c;
    (void)len;
    return 0;
}

static inline sr_cd_status sr_cd_root_open(const char *root_utf8, sr_cd_root *out) {
    (void)root_utf8;
    if (out) out->unused = 0;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline void sr_cd_root_close(sr_cd_root *root) { (void)root; }

static inline sr_cd_status sr_cd_open_file(const sr_cd_root *root, const char *rel_dir,
                                            const char *leaf, sr_cd_file_mode mode,
                                            FILE **out) {
    (void)root; (void)rel_dir; (void)leaf; (void)mode;
    if (out) *out = NULL;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_mkdir_leaf(const sr_cd_root *root, const char *rel) {
    (void)root; (void)rel;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_rename_file(const sr_cd_root *root,
                                              const char *old_rel, const char *new_rel) {
    (void)root; (void)old_rel; (void)new_rel;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_rename_leaf(const sr_cd_root *root, const char *rel,
                                             const char *new_name) {
    (void)root; (void)rel; (void)new_name;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_delete_file(const sr_cd_root *root, const char *rel) {
    (void)root; (void)rel;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_delete_leaf(const sr_cd_root *root, const char *rel_dir,
                                             const char *leaf) {
    (void)root; (void)rel_dir; (void)leaf;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_delete_dir_shallow(const sr_cd_root *root, const char *rel) {
    (void)root; (void)rel;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_remove_dir_empty(const sr_cd_root *root,
                                                   const char *rel) {
    (void)root; (void)rel;
    return SR_CD_UNSUPPORTED_HOST;
}

static inline sr_cd_status sr_cd_chstat(const sr_cd_root *root, const char *rel,
                                        const sr_cd_changes *change) {
    (void)root; (void)rel; (void)change;
    return SR_CD_UNSUPPORTED_HOST;
}

#endif

static inline sr_cd_status sr_cd_set_mode(const sr_cd_root *root, const char *rel,
                                          uint32_t mode) {
    sr_cd_changes change = {SR_CD_MODE, mode, 0u, 0, 0};
    return sr_cd_chstat(root, rel, &change);
}

#endif /* SR_VFS_CONTAINED_H */
