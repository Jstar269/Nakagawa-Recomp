/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Per-run test isolation for native tests (#735 item 8, #745).
 *
 * The native tests must never write synthetic fixtures into the developer's
 * real per-user directories (%LOCALAPPDATA%\Nakagawa on Windows). Each run
 * creates its own temporary root under the system temp directory, points the
 * per-user variables into that root before any fixture is written, and removes
 * the root at exit via atexit.
 *
 * Abort cleanup design:
 * Cleanup is registered strictly via atexit() for normal process exits. A
 * SIGABRT signal handler is intentionally not used because recursive filesystem
 * deletion, string formatting, and Win32/POSIX directory APIs are not
 * async-signal-safe. Calling them from a signal handler during abort() / assert()
 * can deadlock on CRT or heap locks or cause undefined behavior. Furthermore, leaving
 * the temporary directory intact upon assertion failure facilitates post-mortem
 * debugging, while exclusive per-process-id and attempt naming ensures no
 * collision with subsequent test runs.
 */

#if !defined(_WIN32) && !defined(_WIN64)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

/* The per-run root setup and its recursive cleanup run inside assert(); keep
 * them even in a build that defines NDEBUG (#735). */
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "native_test_isolation.h"
#include "nk_data_migrate.h"
#include "nk_platform.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static char g_test_root[NATIVE_TEST_PATH_MAX];
static bool g_test_root_owned = false;

/* One real settings folder the guard watches, and what it held before the run. */
typedef struct RealConfigProbe {
    char path[NATIVE_TEST_PATH_MAX];
    bool existed_before;
    bool input_profiles_existed_before;
    size_t input_profiles_file_count;
    bool disc_profile_existed_before;
    int64_t disc_profile_size;
    uint64_t disc_profile_mtime;
    /* Every file and folder under the settings folder, by relative name and content. */
    uint64_t tree_sum;
    uint64_t tree_entries;
} RealConfigProbe;

/* The real settings folders: on Linux and macOS both layouts' (#324, nk_data_migrate.h), the one in
   use first, since a test that writes into the other one would switch a developer's install. */
#define REAL_CONFIG_PROBES 2
static RealConfigProbe g_real_config[REAL_CONFIG_PROBES];
static size_t g_real_config_count = 0;
static bool g_real_config_captured = false;

/* These host-only catalog tests can link the PGF object file without a GE runtime. */
volatile int g_sr_vram_read_pending;
void sr_oor(uint32_t address, uint32_t value, int store) {
    (void)address; (void)value; (void)store;
    abort();
}
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}

void native_test_set_env(const char *name, const char *value) {
    bool is_clear = (value == NULL || value[0] == '\0');
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wname[NATIVE_TEST_PATH_MAX];
    int name_converted = MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, NATIVE_TEST_PATH_MAX);
    assert(name_converted > 0);
    if (is_clear) {
        assert(_putenv_s(name, "") == 0);
        SetEnvironmentVariableW(wname, NULL);
    } else {
        assert(_putenv_s(name, value) == 0);
        WCHAR wval[NATIVE_TEST_PATH_MAX];
        int val_converted = MultiByteToWideChar(CP_UTF8, 0, value, -1, wval, NATIVE_TEST_PATH_MAX);
        assert(val_converted > 0);
        SetEnvironmentVariableW(wname, wval);
    }
#else
    if (is_clear) {
        assert(unsetenv(name) == 0);
    } else {
        assert(setenv(name, value, 1) == 0);
    }
#endif
}

bool native_test_path_within(const char *child, const char *parent) {
    if (!child || !parent) return false;
    size_t parent_length = strlen(parent);
    if (strlen(child) < parent_length) return false;
    if (strncmp(child, parent, parent_length) != 0) return false;
    return child[parent_length] == '\0' || child[parent_length] == '/' ||
           child[parent_length] == '\\';
}

/* Removes a directory tree without following links: a symlink or a Win32
 * reparse point is removed as itself, never descended into. */
#if defined(_WIN32) || defined(_WIN64)
static bool remove_test_tree_wide(const WCHAR *dir) {
    WCHAR pattern[NATIVE_TEST_PATH_MAX];
    WCHAR child[NATIVE_TEST_PATH_MAX];
    size_t dir_length = wcslen(dir);
    if (dir_length + 3 >= NATIVE_TEST_PATH_MAX) {
        fprintf(stderr, "NATIVE_TEST_ERROR: directory path too long for pattern: %ls\n", dir);
        return false;
    }
    memcpy(pattern, dir, dir_length * sizeof(WCHAR));
    pattern[dir_length] = L'\\';
    pattern[dir_length + 1] = L'*';
    pattern[dir_length + 2] = L'\0';

    bool success = true;
    WIN32_FIND_DATAW found;
    HANDLE handle = FindFirstFileW(pattern, &found);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(found.cFileName, L".") == 0 ||
                wcscmp(found.cFileName, L"..") == 0) continue;
            size_t name_length = wcslen(found.cFileName);
            if (dir_length + 1 + name_length >= NATIVE_TEST_PATH_MAX) {
                fprintf(stderr, "NATIVE_TEST_ERROR: child path exceeds buffer: %ls\\%ls\n",
                        dir, found.cFileName);
                success = false;
                continue;
            }
            memcpy(child, dir, dir_length * sizeof(WCHAR));
            child[dir_length] = L'\\';
            memcpy(child + dir_length + 1, found.cFileName,
                   (name_length + 1) * sizeof(WCHAR));
            bool is_directory =
                (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            bool is_link =
                (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (is_directory && !is_link) {
                if (!remove_test_tree_wide(child)) success = false;
            } else if (is_directory) {
                if (!RemoveDirectoryW(child)) {
                    fprintf(stderr, "NATIVE_TEST_ERROR: could not remove link '%ls' (error %lu)\n",
                            child, (unsigned long)GetLastError());
                    success = false;
                }
            } else {
                BOOL deleted = DeleteFileW(child);
                /* DeleteFileW refuses a read-only file; clear the attribute and try once more. */
                if (!deleted && GetLastError() == ERROR_ACCESS_DENIED &&
                    (found.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0 &&
                    SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL)) {
                    deleted = DeleteFileW(child);
                }
                if (!deleted) {
                    fprintf(stderr, "NATIVE_TEST_ERROR: could not remove file '%ls' (error %lu)\n",
                            child, (unsigned long)GetLastError());
                    success = false;
                }
            }
        } while (FindNextFileW(handle, &found));
        FindClose(handle);
    }
    if (!RemoveDirectoryW(dir)) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            fprintf(stderr, "NATIVE_TEST_ERROR: could not remove directory '%ls' (error %lu)\n",
                    dir, (unsigned long)err);
            success = false;
        }
    }
    return success;
}

bool native_test_remove_tree(const char *path) {
    if (!path || !*path) return false;
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                            (int)(sizeof(wide) / sizeof(wide[0]))) <= 0) {
        fprintf(stderr,
                "NATIVE_TEST_ERROR: native_test_remove_tree failed to convert path '%s' to UTF-16 (error %lu)\n",
                path, (unsigned long)GetLastError());
        return false;
    }
    return remove_test_tree_wide(wide);
}
#else
bool native_test_remove_tree(const char *path) {
    if (!path || !*path) return false;
    /* Attempt the removal before any inspection, so no earlier check can go
     * stale. unlink() removes a symlink as itself and fails on a directory
     * (EISDIR on Linux, EPERM on BSD/macOS); ENOENT means nothing to remove. */
    if (unlink(path) == 0 || errno == ENOENT) return true;
    /* O_NOFOLLOW makes open() refuse a symlink swapped in for the directory,
     * so the walk below cannot descend outside the root. */
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return true;
        if (rmdir(path) == 0 || errno == ENOENT) return true;
        fprintf(stderr, "NATIVE_TEST_ERROR: failed to open directory '%s': %s\n",
                path, strerror(errno));
        return false;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        fprintf(stderr, "NATIVE_TEST_ERROR: fdopendir failed on '%s': %s\n",
                path, strerror(errno));
        return false;
    }
    bool success = true;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) continue;
        char child[NATIVE_TEST_PATH_MAX];
        int written = snprintf(child, sizeof(child), "%s/%s", path,
                               entry->d_name);
        if (written > 0 && (size_t)written < sizeof(child)) {
            if (!native_test_remove_tree(child)) success = false;
        } else {
            fprintf(stderr, "NATIVE_TEST_ERROR: child path overflow in '%s/%s'\n",
                    path, entry->d_name);
            success = false;
        }
    }
    closedir(dir);
    if (rmdir(path) != 0 && errno != ENOENT) {
        fprintf(stderr, "NATIVE_TEST_ERROR: rmdir failed on '%s': %s\n",
                path, strerror(errno));
        success = false;
    }
    return success;
}
#endif

static void cleanup_test_root(void) {
    if (!g_test_root_owned) return;
    g_test_root_owned = false;
#if defined(_WIN32) || defined(_WIN64)
    /* Win32 cannot remove a directory that is a process's working directory,
     * and a failing assertion can leave the working directory inside the root.
     * Move it to the temporary directory first. */
    WCHAR temp[NATIVE_TEST_PATH_MAX];
    DWORD temp_length = GetTempPathW((DWORD)(sizeof(temp) / sizeof(temp[0])), temp);
    if (temp_length > 0 && temp_length < sizeof(temp) / sizeof(temp[0])) {
        SetCurrentDirectoryW(temp);
    }
#endif
    if (!native_test_remove_tree(g_test_root)) {
        fprintf(stderr, "NATIVE_TEST_WARNING: could not remove the temporary root '%s'\n", g_test_root);
    }
}

static bool native_temp_directory(char *out, size_t max_len) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    DWORD count = GetTempPathW((DWORD)(sizeof(wide) / sizeof(wide[0])), wide);
    if (count == 0 || count >= sizeof(wide) / sizeof(wide[0])) return false;
    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)max_len,
                            NULL, NULL) <= 0) return false;
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    if (strlen(tmp) >= max_len) return false;
    memcpy(out, tmp, strlen(tmp) + 1);
#endif
    size_t length = strlen(out);
    while (length > 1 && (out[length - 1] == '\\' || out[length - 1] == '/')) {
        out[--length] = '\0';
    }
#if !defined(_WIN32) && !defined(_WIN64)
    /* The folder itself, not a link to it (macOS's /tmp is one): the player shows and records
     * resolved paths, and a test compares them with paths it makes below this folder. */
    char resolved[NATIVE_TEST_PATH_MAX];
    if (length > 0 && nk_platform_real_path(out, resolved, sizeof(resolved)) &&
        strlen(resolved) < max_len) {
        length = strlen(resolved);
        memcpy(out, resolved, length + 1);
    }
#endif
    return length > 0;
}

/* Creates one directory with a single exclusive create: 1 when this call made
 * it, 0 when the name is already taken, -1 on any other failure. Nothing is
 * checked before the create, so a name planted in the temporary directory is
 * never trusted or raced. */
static int create_exclusive_directory(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                            (int)(sizeof(wide) / sizeof(wide[0]))) <= 0) return -1;
    if (CreateDirectoryW(wide, NULL)) return 1;
    return GetLastError() == ERROR_ALREADY_EXISTS ? 0 : -1;
#else
    if (mkdir(path, 0700) == 0) return 1;
    return errno == EEXIST ? 0 : -1;
#endif
}

void native_test_create_root(const char *tag) {
    native_test_capture_real_config_probe();
    /* A run that starts a second root is done with its first one, which nothing would name
     * at exit any more. */
    if (g_test_root_owned && !native_test_remove_tree(g_test_root)) {
        fprintf(stderr, "NATIVE_TEST_WARNING: could not remove the temporary root '%s'\n", g_test_root);
    }
    g_test_root_owned = false;
    char temp_dir[NATIVE_TEST_PATH_MAX];
    assert(native_temp_directory(temp_dir, sizeof(temp_dir)));
#if defined(_WIN32) || defined(_WIN64)
    unsigned long process_id = (unsigned long)GetCurrentProcessId();
#else
    unsigned long process_id = (unsigned long)getpid();
#endif
    char sep = nk_platform_path_separator();
    bool created = false;
    for (unsigned attempt = 0; attempt < 1000u && !created; ++attempt) {
        int written = snprintf(g_test_root, sizeof(g_test_root),
                               "%s%cnk-native-%s-%lu-%u", temp_dir, sep, tag,
                               process_id, attempt);
        assert(written > 0 && (size_t)written < sizeof(g_test_root));
        int result = create_exclusive_directory(g_test_root);
        if (result < 0) {
            fprintf(stderr, "NATIVE_TEST_ERROR: the test needs a temporary folder it can write to, "
                    "and could not make '%s'\n", g_test_root);
        }
        assert(result >= 0);
        created = result == 1;
    }
    assert(created);
    g_test_root_owned = true;
    (void)atexit(cleanup_test_root);
}

void native_test_isolate_user_data_roots(void) {
    assert(g_test_root_owned);
#if defined(_WIN32) || defined(_WIN64)
    native_test_set_env("LOCALAPPDATA", g_test_root);
    native_test_set_env("APPDATA", g_test_root);
#elif defined(__ANDROID__)
    /* Android has no HOME or XDG folders: the platform layer roots every per-user folder at
       NK_ANDROID_DATA_DIR, which the activities set to <app files>/Nakagawa. */
    char android_root[NATIVE_TEST_PATH_MAX + 32];
    int android_written = snprintf(android_root, sizeof(android_root), "%s/Nakagawa", g_test_root);
    assert(android_written > 0 && (size_t)android_written < sizeof(android_root));
    native_test_set_env("NK_ANDROID_DATA_DIR", android_root);
#else
    static const char *const variables[] = {
        "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"};
    static const char *const subdirs[] = {"cache", "config", "data", "state"};
    native_test_set_env("HOME", g_test_root);
    for (size_t i = 0; i < sizeof(variables) / sizeof(variables[0]); ++i) {
        char path[NATIVE_TEST_PATH_MAX + 32];
        int written = snprintf(path, sizeof(path), "%s/%s", g_test_root,
                               subdirs[i]);
        assert(written > 0 && (size_t)written < sizeof(path));
        native_test_set_env(variables[i], path);
    }
#endif
}

void native_test_assert_cache_root_isolated(void) {
    char cache_dir[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_get_path(NK_PATH_CACHE, cache_dir, sizeof(cache_dir)));
    if (!native_test_path_within(cache_dir, g_test_root)) {
        fprintf(stderr,
                "NATIVE_TEST_GUARD: cache root is outside the temporary root "
                "(cache root '%s', temporary root '%s')\n",
                cache_dir, g_test_root);
        exit(EXIT_FAILURE);
    }
}

void native_test_assert_config_root_isolated(void) {
    char config_dir[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_get_path(NK_PATH_CONFIG, config_dir, sizeof(config_dir)));
    if (!native_test_path_within(config_dir, g_test_root)) {
        fprintf(stderr,
                "NATIVE_TEST_GUARD: config root is outside the temporary root "
                "(config root '%s', temporary root '%s')\n",
                config_dir, g_test_root);
        exit(EXIT_FAILURE);
    }
}

#if defined(_WIN32) || defined(_WIN64)
static bool get_file_metadata(const char *path, int64_t *out_size, uint64_t *out_mtime) {
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                            (int)(sizeof(wide) / sizeof(wide[0]))) <= 0) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &fad)) return false;
    if (out_size) {
        LARGE_INTEGER size;
        size.LowPart = fad.nFileSizeLow;
        size.HighPart = (LONG)fad.nFileSizeHigh;
        *out_size = (int64_t)size.QuadPart;
    }
    if (out_mtime) {
        ULARGE_INTEGER mtime;
        mtime.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        mtime.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        *out_mtime = mtime.QuadPart;
    }
    return true;
}
#else
static bool get_file_metadata(const char *path, int64_t *out_size, uint64_t *out_mtime) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (out_size) *out_size = (int64_t)st.st_size;
    if (out_mtime) *out_mtime = (uint64_t)st.st_mtime;
    return true;
}
#endif

static bool count_files_callback(const char *name, void *ctx) {
    (void)name;
    size_t *count = (size_t *)ctx;
    (*count)++;
    return true;
}

/* A fingerprint of a whole folder tree: the sum of one FNV-1a 64 hash per entry, over its name
 * relative to the folder and, for a file, its bytes. A sum does not depend on listing order. Links
 * and reparse points are hashed by name and never followed; a file that cannot be read is hashed by
 * name and a marker, the same way each time. */
#define TREE_FNV_OFFSET 0xcbf29ce484222325ull
#define TREE_FNV_PRIME 0x100000001b3ull

typedef struct TreeFingerprint {
    uint64_t sum;
    uint64_t entries;
} TreeFingerprint;

static uint64_t tree_fnv1a(uint64_t hash, const void *data, size_t length) {
    const unsigned char *bytes = (const unsigned char *)data;
    for (size_t i = 0; i < length; ++i) {
        hash ^= bytes[i];
        hash *= TREE_FNV_PRIME;
    }
    return hash;
}

static void tree_add_entry(TreeFingerprint *fp, const char *full, const char *relative, char kind) {
    uint64_t hash = tree_fnv1a(TREE_FNV_OFFSET, &kind, 1);
    hash = tree_fnv1a(hash, relative, strlen(relative) + 1);
    if (kind == 'f') {
        FILE *file = full ? nk_fopen_utf8(full, "rb") : NULL;
        if (!file) {
            hash = tree_fnv1a(hash, "?", 1);
        } else {
            unsigned char buffer[4096];
            size_t got;
            while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
                hash = tree_fnv1a(hash, buffer, got);
            }
            if (ferror(file)) hash = tree_fnv1a(hash, "!", 1);
            fclose(file);
        }
    }
    fp->sum += hash;
    fp->entries++;
}

static bool tree_join(char *out, size_t cap, const char *a, char sep, const char *b) {
    int written = a[0] ? snprintf(out, cap, "%s%c%s", a, sep, b) : snprintf(out, cap, "%s", b);
    return written > 0 && (size_t)written < cap;
}

static void tree_fingerprint_walk(TreeFingerprint *fp, const char *dir, const char *relative) {
    char full[NATIVE_TEST_PATH_MAX];
    char rel[NATIVE_TEST_PATH_MAX];
#if defined(_WIN32) || defined(_WIN64)
    WCHAR pattern[NATIVE_TEST_PATH_MAX];
    char pattern_utf8[NATIVE_TEST_PATH_MAX];
    if (!tree_join(pattern_utf8, sizeof(pattern_utf8), dir, '\\', "*") ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pattern_utf8, -1, pattern,
                            (int)(sizeof(pattern) / sizeof(pattern[0]))) <= 0) {
        tree_add_entry(fp, NULL, relative, 'x');
        return;
    }
    WIN32_FIND_DATAW found;
    HANDLE handle = FindFirstFileW(pattern, &found);
    if (handle == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
        char name[NATIVE_TEST_PATH_MAX];
        if (WideCharToMultiByte(CP_UTF8, 0, found.cFileName, -1, name, (int)sizeof(name), NULL, NULL) <= 0 ||
            !tree_join(full, sizeof(full), dir, '\\', name) ||
            !tree_join(rel, sizeof(rel), relative, '/', name)) {
            tree_add_entry(fp, NULL, relative, 'x');
            continue;
        }
        bool is_link = (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        bool is_directory = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (is_link) {
            tree_add_entry(fp, NULL, rel, 'l');
        } else if (is_directory) {
            tree_add_entry(fp, NULL, rel, 'd');
            tree_fingerprint_walk(fp, full, rel);
        } else {
            tree_add_entry(fp, full, rel, 'f');
        }
    } while (FindNextFileW(handle, &found));
    FindClose(handle);
#else
    DIR *handle = opendir(dir);
    if (!handle) return;
    struct dirent *entry;
    while ((entry = readdir(handle)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        struct stat st;
        if (!tree_join(full, sizeof(full), dir, '/', entry->d_name) ||
            !tree_join(rel, sizeof(rel), relative, '/', entry->d_name) || lstat(full, &st) != 0) {
            tree_add_entry(fp, NULL, relative, 'x');
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            tree_add_entry(fp, NULL, rel, 'd');
            tree_fingerprint_walk(fp, full, rel);
        } else if (S_ISREG(st.st_mode)) {
            tree_add_entry(fp, full, rel, 'f');
        } else {
            tree_add_entry(fp, NULL, rel, 'l');
        }
    }
    closedir(handle);
#endif
}

static void add_real_config_probe(const char *path) {
    if (!path || !path[0] || g_real_config_count >= REAL_CONFIG_PROBES) return;
    for (size_t i = 0; i < g_real_config_count; ++i) {
        if (strcmp(g_real_config[i].path, path) == 0) return;
    }
    RealConfigProbe *probe = &g_real_config[g_real_config_count];
    memset(probe, 0, sizeof(*probe));
    int written = snprintf(probe->path, sizeof(probe->path), "%s", path);
    if (written <= 0 || (size_t)written >= sizeof(probe->path)) return;
    g_real_config_count++;
}

static void snapshot_real_config_probe(RealConfigProbe *real) {
    char sep = nk_platform_path_separator();
    char probe[NATIVE_TEST_PATH_MAX + 64];
    real->existed_before = nk_platform_dir_exists(real->path);
    /* add_real_config_probe rejects roots that do not fit this field. */
    snprintf(probe, sizeof(probe), "%.*s%cinput_profiles", NATIVE_TEST_PATH_MAX - 1, real->path, sep);
    real->input_profiles_existed_before = nk_platform_dir_exists(probe);
    if (real->input_profiles_existed_before) {
        real->input_profiles_file_count = 0;
        nk_platform_list_files(probe, count_files_callback, &real->input_profiles_file_count);
    }
    snprintf(probe, sizeof(probe), "%.*s%cinput_profiles%cUCUS98701.json",
             NATIVE_TEST_PATH_MAX - 1, real->path, sep, sep);
    real->disc_profile_existed_before = nk_platform_file_exists(probe);
    real->disc_profile_size = -1;
    real->disc_profile_mtime = 0;
    if (real->disc_profile_existed_before) {
        assert(get_file_metadata(probe, &real->disc_profile_size, &real->disc_profile_mtime));
    }
    TreeFingerprint tree = {0, 0};
    tree_fingerprint_walk(&tree, real->path, "");
    real->tree_sum = tree.sum;
    real->tree_entries = tree.entries;
}

void native_test_capture_real_config_probe(void) {
    if (g_real_config_captured) return;
    g_real_config_captured = true;
    g_real_config_count = 0;
    memset(g_real_config, 0, sizeof(g_real_config));
#if defined(_WIN32) || defined(_WIN64)
    /* The production resolver names the folder, without creating it: LOCALAPPDATA read as UTF-8
       through the wide API, then the Known Folder, then APPDATA. */
    char path[NATIVE_TEST_PATH_MAX];
    if (nk_platform_resolve_path(NK_PATH_CONFIG, path, sizeof(path))) add_real_config_probe(path);
#elif defined(__ANDROID__)
    char path[NATIVE_TEST_PATH_MAX];
    const char *env_android = getenv("NK_ANDROID_DATA_DIR");
    if (env_android && env_android[0]) {
        snprintf(path, sizeof(path), "%s/config", env_android);
        add_real_config_probe(path);
    }
#else
    /* Linux and macOS: the settings folders of both layouts (#324, nk_data_migrate.h), the one in
       use first, named by the production resolver without creating anything. */
    NkUserDataLayout layout;
    if (nk_platform_user_data_layout(&layout)) {
        const NkDataLayoutFolders *in_use = layout.old_in_use ? &layout.old_layout : &layout.new_layout;
        const NkDataLayoutFolders *other = layout.old_in_use ? &layout.new_layout : &layout.old_layout;
        add_real_config_probe(in_use->path[NK_PATH_CONFIG]);
        add_real_config_probe(other->path[NK_PATH_CONFIG]);
    } else {
        char path[NATIVE_TEST_PATH_MAX];
        if (nk_platform_resolve_path(NK_PATH_CONFIG, path, sizeof(path))) add_real_config_probe(path);
    }
#endif
    for (size_t i = 0; i < g_real_config_count; ++i) {
        snapshot_real_config_probe(&g_real_config[i]);
    }
}

void native_test_recapture_real_config_probe(void) {
    g_real_config_captured = false;
    native_test_capture_real_config_probe();
}

static bool real_config_probe_unchanged(const RealConfigProbe *real, char *problem,
                                        size_t problem_size) {
    char sep = nk_platform_path_separator();
    char probe[NATIVE_TEST_PATH_MAX + 64];

    /* The disc profile must not be created if absent before; if it existed before the run, its
     * size and mtime must be unchanged. */
    snprintf(probe, sizeof(probe), "%.*s%cinput_profiles%cUCUS98701.json",
             NATIVE_TEST_PATH_MAX - 1, real->path, sep, sep);
    if (!real->disc_profile_existed_before) {
        if (nk_platform_file_exists(probe)) {
            snprintf(problem, problem_size, "'%s' was created", probe);
            return false;
        }
    } else {
        int64_t current_size = -1;
        uint64_t current_mtime = 0;
        if (!get_file_metadata(probe, &current_size, &current_mtime) ||
            current_size != real->disc_profile_size || current_mtime != real->disc_profile_mtime) {
            snprintf(problem, problem_size, "'%s' was changed or removed", probe);
            return false;
        }
    }

    /* The input profiles folder must not be created if absent; if it existed before, the number
     * of files in it must be unchanged. */
    snprintf(probe, sizeof(probe), "%.*s%cinput_profiles", NATIVE_TEST_PATH_MAX - 1, real->path, sep);
    if (!real->input_profiles_existed_before) {
        if (nk_platform_dir_exists(probe)) {
            snprintf(problem, problem_size, "'%s' was created", probe);
            return false;
        }
    } else {
        size_t current_count = 0;
        nk_platform_list_files(probe, count_files_callback, &current_count);
        if (current_count != real->input_profiles_file_count) {
            snprintf(problem, problem_size, "the files in '%s' changed", probe);
            return false;
        }
    }

    /* The settings folder itself must not be created if absent. */
    if (!real->existed_before && nk_platform_dir_exists(real->path)) {
        snprintf(problem, problem_size, "'%.*s' was created", NATIVE_TEST_PATH_MAX - 1, real->path);
        return false;
    }

    /* No file or folder under it may be added, removed, renamed or rewritten, whatever its size
     * and timestamp. */
    TreeFingerprint tree = {0, 0};
    tree_fingerprint_walk(&tree, real->path, "");
    if (tree.sum != real->tree_sum || tree.entries != real->tree_entries) {
        snprintf(problem, problem_size, "a file or folder under '%.*s' was added, removed or rewritten",
                 NATIVE_TEST_PATH_MAX - 1, real->path);
        return false;
    }
    return true;
}

bool native_test_real_config_unchanged(char *problem, size_t problem_size) {
    char ignored[8];
    if (!problem || problem_size == 0) {
        problem = ignored;
        problem_size = sizeof(ignored);
    }
    problem[0] = '\0';
    for (size_t i = 0; i < g_real_config_count; ++i) {
        if (!real_config_probe_unchanged(&g_real_config[i], problem, problem_size)) return false;
    }
    return true;
}

void native_test_assert_real_config_untouched(void) {
    char problem[2 * NATIVE_TEST_PATH_MAX + 64];
    if (!native_test_real_config_unchanged(problem, sizeof(problem))) {
        fprintf(stderr, "NATIVE_TEST_GUARD: the real settings folder was touched: %s\n", problem);
        abort();
    }
}

const char *native_test_get_root(void) {
    return g_test_root;
}

const char *native_test_get_real_config_probe(void) {
    return g_real_config_count > 0 ? g_real_config[0].path : "";
}

const char *native_test_get_real_config_probe_at(size_t index) {
    return index < g_real_config_count ? g_real_config[index].path : "";
}

#if defined(_WIN32) || defined(_WIN64)
static HANDLE g_unstoppable;

void native_test_make_unstoppable(NkProcessHandle *process, NkProcessHandle *real) {
    assert(!g_unstoppable && process->is_active && process->native_handle);
    *real = *process;
    assert(DuplicateHandle(GetCurrentProcess(), (HANDLE)real->native_handle, GetCurrentProcess(),
                           &g_unstoppable, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           0));
    process->native_handle = g_unstoppable;
    process->job_handle = NULL;
}

void native_test_make_stoppable(NkProcessHandle *process, const NkProcessHandle *real) {
    /* A session that let go of the child has closed the handle itself. */
    if (process->native_handle == g_unstoppable) assert(CloseHandle(g_unstoppable));
    g_unstoppable = NULL;
    *process = *real;
}
#else
static pid_t g_unstoppable;

void native_test_make_unstoppable(NkProcessHandle *process, NkProcessHandle *real) {
    assert(!g_unstoppable && process->is_active);
    *real = *process;
    g_unstoppable = fork();
    assert(g_unstoppable >= 0);
    if (g_unstoppable == 0) {
        (void)alarm(120);   /* a test that aborts leaves nothing behind for long */
        for (;;) (void)pause();
    }
    process->process_id = (int)g_unstoppable;
    process->native_handle = (void *)(intptr_t)g_unstoppable;
}

void native_test_make_stoppable(NkProcessHandle *process, const NkProcessHandle *real) {
    assert(g_unstoppable > 0 && kill(g_unstoppable, SIGKILL) == 0);
    assert(waitpid(g_unstoppable, NULL, 0) == g_unstoppable);
    g_unstoppable = 0;
    *process = *real;
}
#endif
