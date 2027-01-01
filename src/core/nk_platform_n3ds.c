/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The 3DSX runtime uses libctru's ROMFS and SDMC devoptabs. Only the host
 * services needed by the runtime are linked. No host path grants the guest
 * a writable Memory Stick overlay. */

/* A newlib (POSIX) backend: on a Windows host nk_platform_win32.c is the
 * backend, and MinGW has neither realpath() nor a two-argument mkdir(). */
#if !defined(_WIN32) && !defined(_WIN64)

/* realpath() is XSI, and off_t, fseeko(), ftello() and PATH_MAX are POSIX:
 * a strict C11 compile declares none of them without these. _DEFAULT_SOURCE
 * keeps the BSD and SVID declarations newlib shows by default, which an
 * explicit _POSIX_C_SOURCE would otherwise withdraw. */
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "nk_platform.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __3DS__
#include <3ds.h>
#endif

#ifdef NK_NEWLIB_DATA
#define NK_3DS_DATA NK_NEWLIB_DATA
#else
#define NK_3DS_DATA "sdmc:/3ds/nakagawa-lite"
#endif
#define NK_3DS_LOGS NK_3DS_DATA "/logs"

static bool copy_path(const char *path, char *out, size_t cap) {
    size_t length = strlen(path);
    if (!out || length >= cap) return false;
    memcpy(out, path, length + 1u);
    return true;
}

int nk_fseek64(FILE *f, int64_t offset, int whence) {
    off_t native = (off_t)offset;
    if ((int64_t)native != offset) {
        errno = EOVERFLOW;
        return -1;
    }
    return fseeko(f, native, whence);
}

uint64_t nk_platform_skip_file_hole(FILE *file, uint64_t offset, uint64_t end) {
    (void)file;
    (void)end;
    return offset;
}

int64_t nk_ftell64(FILE *f) {
    return ftello(f);
}

char nk_platform_path_separator(void) { return '/'; }
bool nk_platform_is_path_separator(char c) { return c == '/'; }

bool nk_platform_file_write_time(FILE *file, NkFileWriteTime *out) {
    struct stat st;
    if (!file || !out || fstat(fileno(file), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    *out = (NkFileWriteTime){st.st_mtime, 0u};
    return true;
}

bool nk_platform_file_exists(const char *path) {
    struct stat info;
    return path && stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

bool nk_platform_dir_exists(const char *path) {
    struct stat info;
    return path && stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

bool nk_platform_path_missing(const char *path) {
    struct stat info;
    return path && *path && stat(path, &info) < 0 && (errno == ENOENT || errno == ENOTDIR);
}

bool nk_platform_resolve_app_data_dir(char *out, size_t cap) {
    return copy_path(NK_3DS_DATA, out, cap);
}

static bool ensure_directory(const char *path) {
    return mkdir(path, 0777) == 0 || (errno == EEXIST && nk_platform_dir_exists(path));
}

bool nk_platform_get_path(NkPathType type, char *out, size_t cap) {
    const char *dir = type == NK_PATH_DATA ? NK_3DS_DATA :
                      type == NK_PATH_LOGS ? NK_3DS_LOGS : NULL;
    if (!dir || !out || strlen(dir) >= cap) return false;
#ifndef NK_NEWLIB_DATA
    if (!ensure_directory("sdmc:/3ds")) return false;
#endif
    if (!ensure_directory(NK_3DS_DATA) ||
        (type == NK_PATH_LOGS && !ensure_directory(NK_3DS_LOGS))) return false;
    return copy_path(dir, out, cap);
}

int nk_platform_env_utf8(const char *name, char *out, size_t cap) {
    if (!out || !cap) return -1;
    out[0] = '\0';
    const char *value = name ? getenv(name) : NULL;
    if (!value) return 0;
    return copy_path(value, out, cap) ? 1 : -1;
}

#ifdef __3DS__
bool nk_platform_random_bytes(void *out, size_t n) {
    if (n == 0) return true;
    if (!out || R_FAILED(psInit())) return false;
    Result result = PS_GenerateRandomBytes(out, n);
    psExit();
    return R_SUCCEEDED(result);
}
#endif

/* FAT does not supply owner-only permissions. Creating a file on that
 * basis would violate the private-storage contract. */
bool nk_platform_mkdir_p_private(const char *path) {
    (void)path;
    errno = ENOTSUP;
    return false;
}

FILE *nk_platform_fopen_private(const char *path, const char *mode) {
    (void)path;
    (void)mode;
    errno = ENOTSUP;
    return NULL;
}

bool nk_platform_absolute_path(const char *path, char *out, size_t cap) {
    char resolved[PATH_MAX];
    return path && out && realpath(path, resolved) && copy_path(resolved, out, cap);
}

int64_t nk_platform_get_file_size(const char *path) {
    struct stat info;
    return path && stat(path, &info) == 0 && S_ISREG(info.st_mode) ? info.st_size : -1;
}

/* Platform-owned output is confined to the application's SDMC directory.
 * No relative, traversal or devoptab-switching path is a valid destination. */
static bool app_output_path(const char *path) {
    const size_t root = sizeof NK_3DS_DATA - 1u;
    if (!path || strncmp(path, NK_3DS_DATA, root) != 0) return false;
    if (path[root] != '/') return false;
    for (const char *p = path + root + 1u; ; ) {
        const size_t n = strcspn(p, "/:\\");
        /* Trailing dots/spaces can be normalized by FAT name lookup. */
        if (!n || p[n - 1u] == '.' || p[n - 1u] == ' ') return false;
        if (!p[n]) return true;
        if (p[n] != '/') return false;
        p += n + 1u;
    }
}

#ifdef NK_NEWLIB_DATA
/* A single link-free volume. The port mounts the parent of NK_NEWLIB_DATA. */
bool nk_platform_path_is_absolute(const char *path) { return path && path[0] == '/'; }

NkEntryKind nk_platform_inspect_entry(const char *path, uint64_t *size) {
    struct stat info;
    if (!path) return NK_ENTRY_UNKNOWN;
    if (stat(path, &info) != 0)
        return errno == ENOENT || errno == ENOTDIR ? NK_ENTRY_MISSING : NK_ENTRY_UNKNOWN;
    if (S_ISDIR(info.st_mode)) return NK_ENTRY_DIRECTORY;
    if (!S_ISREG(info.st_mode) || info.st_size < 0) return NK_ENTRY_OTHER;
    if (size) *size = (uint64_t)info.st_size;
    return NK_ENTRY_FILE;
}
#endif

bool nk_platform_mkdir_p(const char *path) {
    char dir[PATH_MAX];
    if (!path || (strcmp(path, NK_3DS_DATA) && !app_output_path(path)) ||
        !copy_path(path, dir, sizeof dir)) return false;
    for (char *p = dir + sizeof NK_3DS_DATA - 1u; ; ++p) {
        if (*p && *p != '/') continue;
        char end = *p;
        *p = 0;
        if (!ensure_directory(dir)) return false;
        if (!end) return true;
        *p = end;
    }
}

#ifdef NK_NEWLIB_MEMALIGN
#include <malloc.h>
int posix_memalign(void **out, size_t alignment, size_t bytes) {
    if (alignment < sizeof(void *) || (alignment & (alignment - 1u))) return EINVAL;
    void *p = memalign(alignment, bytes);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
#endif

int nk_remove_utf8(const char *path) {
    if (!app_output_path(path)) { errno = EACCES; return -1; }
    return unlink(path);
}

int nk_rename_utf8(const char *from, const char *to) {
    if (!app_output_path(from) || !app_output_path(to)) { errno = EACCES; return -1; }
    return rename(from, to);
}

bool nk_platform_sjis_to_host_path(const char *member, char *out_path, size_t out_size) {
    if (!member || !out_path || out_size == 0) return false;
    size_t length = strlen(member);
    if (length >= out_size) return false;
    memcpy(out_path, member, length + 1u);
    return true;
}

#endif /* !_WIN32 */
