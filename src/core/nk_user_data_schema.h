/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Versioned per-user files: the rule each writer of a persistent user file
 * (library.json, settings.json, the controller and keyboard profile) applies
 * before it replaces that file, so that no update, and no return to an older
 * player, loses what another player version wrote.
 *
 * Every such file is a JSON object with an integer "schema_version". Its reader
 * migrates an older version forward one step at a time (v1 -> v2 -> ... ->
 * current) and refuses a newer one by name. Before a writer replaces the file:
 *
 * - a file at this build's version is replaced as usual;
 * - a file at an OLDER version is first copied, byte for byte, to
 *   "<file>.v<version>.bak". The copy is complete and in place before the
 *   replacement starts, a failed copy stops the write, and an earlier backup
 *   of the same version is replaced by the newer original;
 * - a file at a NEWER version is never replaced: a later player wrote it, and
 *   this one cannot know what a rewrite would drop (NK_ERROR_NEWER_SCHEMA);
 * - a file that is there but cannot be opened or read (a sharing violation, a
 *   read error, no memory to read it into) is never replaced: its version is
 *   unknown, and it may be a newer player's (NK_ERROR_IO);
 * - a file over the reader's bound is never replaced. Its version is unknown;
 * - a file read whole with no readable version (empty, corrupt, not JSON) is
 *   replaced: its reader has already reported it and fallen back.
 *
 * The rule lives in the writer, not in reader state, so it holds whichever path
 * reaches the write. docs/RUNTIME_PACKAGING_ARCHITECTURE.md ("Per-user data
 * formats and versions") lists each file and its versions.
 *
 * Header-only: every translation unit that writes one of these files already
 * links nk_json.c and the platform layer, and no build list needs another
 * source. */

#ifndef NK_USER_DATA_SCHEMA_H
#define NK_USER_DATA_SCHEMA_H

#include "nk_input_profile.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_types.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* nk_user_data_file_version results that are not a version. */
#define NK_USER_DATA_VERSION_ABSENT (-1L)
/* Read whole, and not a JSON object with a schema_version. */
#define NK_USER_DATA_VERSION_UNREADABLE (-2L)
/* There, but it could not be opened or read, or no memory held it. */
#define NK_USER_DATA_VERSION_IO_FAILED (-3L)
/* Larger than the bound it was read under. */
#define NK_USER_DATA_VERSION_OVERSIZE (-4L)

/* The top-level integer schema_version of the JSON file at `path`, read under a
 * `max_bytes` bound; NK_USER_DATA_VERSION_ABSENT when there is no such file,
 * NK_USER_DATA_VERSION_IO_FAILED when it is there but cannot be read,
 * NK_USER_DATA_VERSION_OVERSIZE when it is larger than `max_bytes`, and
 * NK_USER_DATA_VERSION_UNREADABLE when it was read but is not such an object. */
static inline long nk_user_data_file_version(const char *path, size_t max_bytes) {
    if (!path || !path[0]) return NK_USER_DATA_VERSION_UNREADABLE;
    if (!nk_platform_file_exists(path)) return NK_USER_DATA_VERSION_ABSENT;
    if (max_bytes >= SIZE_MAX) return NK_USER_DATA_VERSION_IO_FAILED;
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return NK_USER_DATA_VERSION_IO_FAILED;
    char *text = (char *)malloc(max_bytes + 1u);
    if (!text) {
        fclose(file);
        return NK_USER_DATA_VERSION_IO_FAILED;
    }
    size_t length = fread(text, 1u, max_bytes + 1u, file);
    bool read_failed = ferror(file) != 0;
    fclose(file);
    if (read_failed) {
        free(text);
        return NK_USER_DATA_VERSION_IO_FAILED;
    }
    if (length > max_bytes) {
        free(text);
        return NK_USER_DATA_VERSION_OVERSIZE;
    }
    long version = NK_USER_DATA_VERSION_UNREADABLE;
    if (length > 0u) {
        char error[64];
        NkJsonNode *root = nk_json_parse(text, length, error, sizeof(error));
        int64_t value = 0;
        if (root && nk_json_is_object(root) &&
            nk_json_get_int64(nk_json_obj_get(root, "schema_version"), &value) &&
            value >= 0 && value <= 1000000) {
            version = (long)value;
        }
        if (root) nk_json_free(root);
    }
    free(text);
    return version;
}

/* "<path>.v<version>.bak", the name an older file is kept under. */
static inline bool nk_user_data_backup_path(const char *path, long version, char *out,
                                            size_t out_size) {
    if (!path || !out || out_size == 0u || version < 0) return false;
    int written = snprintf(out, out_size, "%s.v%ld.bak", path, version);
    return written > 0 && (size_t)written < out_size;
}

/* Copies `path` to its backup through a temporary sibling, so a backup is
 * either the complete original or not there. */
static inline bool nk_user_data_backup_version(const char *path, long version) {
    char backup[NK_MAX_PATH + 32];
    char temporary[NK_MAX_PATH + 40];
    if (!nk_user_data_backup_path(path, version, backup, sizeof(backup))) return false;
    int written = snprintf(temporary, sizeof(temporary), "%s.tmp", backup);
    if (written <= 0 || (size_t)written >= sizeof(temporary)) return false;
    FILE *source = nk_fopen_utf8(path, "rb");
    if (!source) return false;
    FILE *copy = nk_fopen_utf8(temporary, "wb");
    if (!copy) {
        fclose(source);
        return false;
    }
    bool copied = true;
    char block[8192];
    size_t length;
    while ((length = fread(block, 1u, sizeof(block), source)) > 0u) {
        if (fwrite(block, 1u, length, copy) != length) {
            copied = false;
            break;
        }
    }
    if (ferror(source)) copied = false;
    fclose(source);
    if (fflush(copy) != 0) copied = false;
    if (fclose(copy) != 0) copied = false;
    if (copied && nk_rename_utf8(temporary, backup) == 0) return true;
    (void)nk_remove_utf8(temporary);
    return false;
}

/* Applies the rule above to the file a writer is about to replace with one at
 * `current_version`. NK_OK lets the write go ahead (after any backup);
 * NK_ERROR_NEWER_SCHEMA refuses it for a newer file, and NK_ERROR_IO for a file
 * that could not be read or one whose backup could not be made.
 * `out_found_version`, when given, receives what nk_user_data_file_version read. */
static inline NkResult nk_user_data_prepare_replace(const char *path, long current_version,
                                                    size_t max_bytes,
                                                    long *out_found_version) {
    long found = nk_user_data_file_version(path, max_bytes);
    if (out_found_version) *out_found_version = found;
    if (found == NK_USER_DATA_VERSION_IO_FAILED || found == NK_USER_DATA_VERSION_OVERSIZE)
        return NK_ERROR_IO;
    if (found < 0 || found == current_version) return NK_OK;
    if (found > current_version) return NK_ERROR_NEWER_SCHEMA;
    return nk_user_data_backup_version(path, found) ? NK_OK : NK_ERROR_IO;
}

/* Local play time belongs to a game, across package rebuilds. A checked image
 * has the library's SHA-1 as well as its disc ID. Never put a path in the name. */
static inline bool nk_play_time_path(char path[NK_MAX_PATH], const char *root,
                                     const char *id, const char *sha1, bool create) {
    if (!root || !nk_platform_path_is_absolute(root) || !nk_input_profile_disc_id_safe(id) ||
        (*sha1 && (strlen(sha1) != 40 || sha1[strspn(sha1, "0123456789abcdef")]))) return false;
    char sep = nk_platform_path_separator();
    int n = snprintf(path, NK_MAX_PATH, "%s%ctitles", root, sep);
    if (n <= 0 || n >= NK_MAX_PATH) return false;
    const char *parts[] = {id, "played"};
    for (size_t i = 0; i < 2; ++i) {
        if (create && !nk_platform_mkdir_p_private(path)) return false;
        uint64_t size;
        NkEntryKind kind = nk_platform_inspect_entry(path, &size);
        if (kind != NK_ENTRY_DIRECTORY && kind != NK_ENTRY_MISSING) return false;
        int added = snprintf(path + n, NK_MAX_PATH - n, "%c%s", sep, parts[i]);
        if (added <= 0 || added >= NK_MAX_PATH - n) return false;
        n += added;
    }
    int added = snprintf(path + n, NK_MAX_PATH - n, "%s%s.json", *sha1 ? "-" : "", sha1);
    return added > 0 && added < NK_MAX_PATH - n;
}

static inline bool nk_play_time_read(const char *path, uint64_t *ms) {
    *ms = 0;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return nk_platform_path_missing(path);
    char text[256], error[64];
    size_t n = fread(text, 1, sizeof(text), file);
    bool whole = n < sizeof(text) && !ferror(file);
    fclose(file);
    if (!whole) return false;
    NkJsonNode *root = nk_json_parse(text, n, error, sizeof(error));
    if (!root) return false;
    int64_t version, value;
    bool ok = nk_json_get_int64(nk_json_obj_get(root, "schema_version"), &version) &&
              version == 1 && nk_json_get_int64(nk_json_obj_get(root, "ms"), &value) && value >= 0;
    nk_json_free(root);
    if (ok) *ms = (uint64_t)value;
    return ok;
}

/* Add only this interval under the lock. A reset or another run may have
 * changed the total since the last checkpoint. Never replace an unknown file. */
static inline bool nk_play_time_store(const char *path, uint64_t add, bool reset) {
    char name[NK_MAX_PATH + 8];
    NkFileLock lock = {0};
    snprintf(name, sizeof(name), "%s.lock", path);
    if (!nk_platform_file_lock_acquire(&lock, name, 0)) return false;
    uint64_t ms;
    bool ok = nk_play_time_read(path, &ms) && add <= INT64_MAX - ms;
    if (ok) {
        snprintf(name, sizeof(name), "%s.tmp", path);
        (void)nk_remove_utf8(name);
        FILE *out = nk_platform_fopen_private(name, "wbx");
        ok = out && fprintf(out, "{\"schema_version\":1,\"ms\":%llu}\n",
                            (unsigned long long)(reset ? 0 : ms + add)) > 0 &&
             nk_platform_sync_file(out);
        if (out && fclose(out)) ok = false;
        if (ok) ok = nk_rename_utf8(name, path) == 0;
        if (!ok && out) (void)nk_remove_utf8(name);
    }
    nk_platform_file_lock_release(&lock);
    return ok;
}

typedef struct {
    uint64_t last, pending, retry;
    bool running;
} NkPlayTime;

/* Charge the interval to the state at its start. Save on leaving play and
 * twice a minute so a missed frame at the deadline still leaves time. */
static inline bool nk_play_time_tick(NkPlayTime *clock, const char *path, uint64_t now,
                                     bool focused, bool hidden, bool paused) {
    if (clock->running && now >= clock->last) clock->pending += now - clock->last;
    clock->last = now;
    clock->running = focused && !hidden && !paused;
    if (!clock->pending || (clock->running && clock->pending < 30000) || now < clock->retry)
        return true;
    if (!nk_play_time_store(path, clock->pending, false)) {
        clock->retry = now + 5000;
        return false;
    }
    clock->pending = 0;
    return true;
}

#endif /* NK_USER_DATA_SCHEMA_H */
