/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * Starts a built game. For a library entry it finds the staged executable and
 * the title's runtime package, checks both again just before starting,
 * resolves the folders the game reads its data from, and starts the game as a
 * child process (nk_platform_spawn_process) with the arguments and environment
 * the runtime expects. nk_launch_is_running(), nk_launch_wait() and
 * nk_launch_stop() let the player follow and end that process, and
 * nk_launch_keep_run_log() keeps the run's output in the player's logs folder.
 */

#include "nk_launch.h"
#include "nk_adhoc_relay.h"
#include "nk_pbp_homebrew.h"
#include "nk_memstick_layout.h"
#include "nk_library.h"
#include "nk_iso.h"
#include "nk_shared_helpers.h"
#include "nk_title_manifest.h"
#include "nk_font_slots.h"
#include "../rt/prx_loader.h"
#include "generated/nk_title_catalog.h"
#include "../rt/recomp.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NK_LAUNCH_MAX_ELF_BYTES (256u * 1024u * 1024u)
#define NK_LAUNCH_MAX_PH_TABLE_BYTES (4u * 1024u * 1024u)
#define NK_LAUNCH_MAX_PROGRAM_HEADERS 4096u
#define NK_ELF_PT_LOAD 1u
#define NK_ELF_PF_X 1u

static inline void safe_copy_path(char *dest, size_t dest_size, const char *src) {
    (void)nk_shared_text_copy(dest, dest_size, src, NK_SHARED_TEXT_COPY_TRUNCATE);
}

static uint16_t launch_read_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t launch_read_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* SrPrxImageRead over an open staged file. */
static bool launch_file_read(void *context, uint64_t offset, void *dst, uint32_t bytes) {
    FILE *file = (FILE *)context;
    return nk_fseek64(file, (int64_t)offset, SEEK_SET) == 0 &&
           fread(dst, 1, bytes, file) == bytes;
}

static void launch_error(char *error_message, size_t error_message_size,
                         const char *message) {
    if (!error_message || error_message_size == 0) return;
    snprintf(error_message, error_message_size, "%s",
             message ? message : "launch validation failed");
}

static bool launch_join_path(const char *base, const char *relative,
                             char *out_path, size_t out_size) {
    if (!base || !base[0] || !relative || !relative[0] ||
        !out_path || out_size == 0) return false;
    return nk_shared_path_join(out_path, out_size, base, relative,
                               nk_platform_path_separator(), NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_REJECT_ABSOLUTE_RIGHT |
                                   NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

bool nk_launch_adhoc_off_path(const char *boot_event_path, char *out, size_t out_size) {
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    if (!boot_event_path || !boot_event_path[0]) return false;
    int w = snprintf(out, out_size, "%s.online-off", boot_event_path);
    if (w <= 0 || (size_t)w >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* A package runs the runtime that built it. Look for the names its readers
   use. Leave unreadable executables to the launcher's own error reporting. */
typedef struct {
    unsigned feature;
    const char *name;
} LaunchMarker;

static const LaunchMarker launch_markers[] = {
    {NK_RUNTIME_CHEATS, "SR_CHEATS_FILE"},
    {NK_RUNTIME_CHOICES, "SR_CHEATS_CHOICES"},
    {NK_RUNTIME_RECORD, "SR_RECORD_PLAYED"},
    {NK_RUNTIME_CROSS_PLAY, "SR_ADHOC_CROSS_PLAY"},
    {NK_RUNTIME_SECOND_STICK, "second_stick"},
    {NK_RUNTIME_SHAPE, "wideshape"},
    {NK_RUNTIME_LINES, "ACE_MODE: lines smooth"},
    {NK_RUNTIME_LANGUAGE, "SR_GAME_LANGUAGE"},
    {NK_RUNTIME_HDR, "SR_HDR"},
    {NK_RUNTIME_CAPTIONS, "SR_MOVIE_CAPTIONS"},
    {NK_RUNTIME_FF_SPEED, "SR_FAST_FORWARD_SPEED"}
};

/* Read the executable once, including markers split across blocks. */
static unsigned launch_missing(const char *path, const LaunchMarker *markers, size_t count,
                               unsigned requested) {
    unsigned missing = 0;
    size_t overlap = 0, kept = 0;
    for (size_t i = 0; i < count; ++i) {
        missing |= markers[i].feature & requested;
        size_t tail = strlen(markers[i].name) - 1;
        if (tail > overlap) overlap = tail;
    }
    FILE *file = path && *path ? nk_fopen_utf8(path, "rb") : NULL;
    if (!file) return 0;
    unsigned char block[65536];
    while (missing) {
        size_t got = fread(block + kept, 1, sizeof(block) - kept, file);
        if (!got) break;
        size_t have = kept + got;
        for (size_t m = 0; m < count; ++m) {
            if (!(missing & markers[m].feature)) continue;
            const char *name = markers[m].name;
            size_t len = strlen(name);
            const unsigned char *at = block, *end = block + have;
            while ((size_t)(end - at) >= len) {
                at = memchr(at, name[0], (size_t)(end - at) - len + 1);
                if (!at) break;
                if (memcmp(at, name, len) == 0) {
                    missing &= ~markers[m].feature;
                    break;
                }
                ++at;
            }
        }
        kept = have < overlap ? have : overlap;
        memmove(block, block + have - kept, kept);
    }
    if (ferror(file)) missing = 0;
    fclose(file);
    return missing;
}

static bool launch_runtime_names(const char *path, const char *name) {
    const LaunchMarker marker = {1, name};
    return !launch_missing(path, &marker, 1, 1);
}

static unsigned launch_missing_features(const char *path, unsigned features) {
    return launch_missing(path, launch_markers, sizeof(launch_markers) / sizeof(launch_markers[0]),
                          features);
}

unsigned nk_launch_runtime_missing(const char *path) {
    return launch_missing_features(path, ~0u);
}

bool nk_launch_runtime_reads_cheats(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_CHEATS);
}

/* The same question for recording a run a person plays (#4969). */
bool nk_launch_runtime_records_play(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_RECORD);
}

/* The same question for the Cheats panel's saved choices: a runtime built before them reads the
   cheat file and ignores the choices, so it would run a cheat the user turned off. */
bool nk_launch_runtime_reads_cheat_choices(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_CHOICES);
}

/* And for "Play with PSP and PPSSPP players" (#4952): a runtime built before it plays with everyone. */
static bool launch_runtime_reads_cross_play(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_CROSS_PLAY);
}

/* The key's own name, in the runtime's table of the line's keys (src/rt/ace.c). */
bool nk_launch_runtime_reads_wide_shape(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_SHAPE);
}

/* The runtime's own start line for the part (src/rt/ace.c): the key's name alone is too common a word. */
bool nk_launch_runtime_reads_smooth_lines(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_LINES);
}

/* <user_data_root>/cheats/cheat.db, the cheat database Settings downloads or imports
   (src/player/cheat_db.h). */
static bool launch_cheat_database_path(const char *user_data_root, char *out_path, size_t out_size) {
    char sep = nk_platform_path_separator();
    int written = snprintf(out_path, out_size, "%s%ccheats%ccheat.db", user_data_root, sep, sep);
    return written > 0 && (size_t)written < out_size;
}

/* The profile member's name, in the runtime's profile reader (nk_input_profile.c). */
bool nk_launch_runtime_reads_second_stick(const char *executable_path) {
    return !launch_missing_features(executable_path, NK_RUNTIME_SECOND_STICK);
}

/* The cheat file a launch with cheats on names (#2639): the one the session names, else
   <user_data_root>/cheats/<DISC>.ini with the disc ID as the package folders spell it
   (ULUS12345), or, when that file does not exist, <user_data_root>/cheats/cheat.db if that
   does. False, with `out_path` empty, when the session names none and has no per-user
   data directory or no PSP disc ID, or the path does not fit; the runtime then says that no
   file is named and applies nothing. */
static bool launch_cheats_file_for(const char *named, const char *user_data_root, const char *disc_id,
                                   char *out_path, size_t out_size) {
    int written;
    if (!out_path || out_size == 0u) return false;
    out_path[0] = '\0';
    if (named && named[0]) {
        written = snprintf(out_path, out_size, "%s", named);
    } else {
        char disc[NK_MAX_DISC_ID_LEN + 8];
        char sep = nk_platform_path_separator();
        if (!user_data_root || !user_data_root[0] || !disc_id ||
            !nk_title_manifest_package_dir_name(disc_id, NULL, disc, sizeof(disc))) {
            return false;
        }
        written = snprintf(out_path, out_size, "%s%ccheats%c%s.ini", user_data_root, sep,
                           sep, disc);
        /* No file of the title's own, but a cheat database (cheats/cheat.db, which Settings
           downloads or imports; src/player/cheat_db.h): the runtime reads this disc's _S
           section of it. The title's own file always wins. */
        if (written >= 0 && (size_t)written < out_size && !nk_platform_file_exists(out_path)) {
            char database[NK_MAX_PATH];
            if (launch_cheat_database_path(user_data_root, database, sizeof(database)) &&
                strlen(database) < out_size && nk_platform_file_exists(database)) {
                written = snprintf(out_path, out_size, "%s", database);
            }
        }
    }
    if (written < 0 || (size_t)written >= out_size) {
        out_path[0] = '\0';
        return false;
    }
    return true;
}

static bool launch_cheats_file(const NkLaunchSession *session, char *out_path, size_t out_size) {
    return launch_cheats_file_for(session->config.cheats_file, session->user_data_root, session->disc_id,
                                  out_path, out_size);
}

bool nk_launch_title_cheats_file(const char *user_data_root, const char *disc_id, char *out_path,
                                 size_t out_size) {
    return launch_cheats_file_for(NULL, user_data_root, disc_id, out_path, out_size);
}

/* <user_data_root>/cheats/<DISC><suffix>, for the files of saved cheat choices. */
static bool launch_choices_file(const char *user_data_root, const char *disc_id, const char *suffix,
                                char *out_path, size_t out_size) {
    char disc[NK_MAX_DISC_ID_LEN + 8];
    char sep = nk_platform_path_separator();
    int written;
    if (!out_path || out_size == 0u) return false;
    out_path[0] = '\0';
    if (!user_data_root || !user_data_root[0] || !disc_id ||
        !nk_title_manifest_package_dir_name(disc_id, NULL, disc, sizeof(disc))) {
        return false;
    }
    written = snprintf(out_path, out_size, "%s%ccheats%c%s%s", user_data_root, sep, sep, disc, suffix);
    if (written < 0 || (size_t)written >= out_size) {
        out_path[0] = '\0';
        return false;
    }
    return true;
}

bool nk_launch_cheat_choices_path(const char *user_data_root, const char *disc_id, const char *cheats_file,
                                  char *out_path, size_t out_size) {
    char database[NK_MAX_PATH];
    const bool from_database = cheats_file && user_data_root &&
                               launch_cheat_database_path(user_data_root, database, sizeof(database)) &&
                               strcmp(database, cheats_file) == 0;
    return launch_choices_file(user_data_root, disc_id, from_database ? ".db.choices" : ".own.choices",
                               out_path, out_size);
}

bool nk_launch_saved_cheat_choices(const char *user_data_root, const char *disc_id, const char *cheats_file,
                                   char *out_path, size_t out_size) {
    if (nk_launch_cheat_choices_path(user_data_root, disc_id, cheats_file, out_path, out_size) &&
        nk_platform_file_exists(out_path)) {
        return true;
    }
    if (launch_choices_file(user_data_root, disc_id, ".choices", out_path, out_size) &&
        nk_platform_file_exists(out_path)) {
        return true;
    }
    if (out_path && out_size > 0u) out_path[0] = '\0';
    return false;
}

/* At most eight runs can wait for Python, including runs left by a crash. */
typedef struct {
    const char *recover;
    int count;
} PlayRuns;

static bool launch_publish_run(const char *part) {
    char path[NK_MAX_PATH];
    size_t n = strlen(part);
    if (n < 5 || n >= sizeof(path) || strcmp(part + n - 5, ".part")) return false;
    memcpy(path, part, n - 5);
    memcpy(path + n - 5, ".txt", sizeof(".txt"));
    return nk_rename_noreplace_utf8(part, path) == 0;
}

static bool launch_count_run(const char *name, void *ctx) {
    PlayRuns *runs = ctx;
    const char *ext = strrchr(name, '.');
    if (strncmp(name, "miss-", 5) || !ext) return true;
    if (strcmp(ext, ".part") == 0) {
        char path[NK_MAX_PATH];
        if (runs->recover && (!launch_join_path(runs->recover, name, path, sizeof(path)) ||
                              !launch_publish_run(path)))
            fprintf(stderr, "Could not recover a code path list.\n");
    } else if (strcmp(ext, ".txt") != 0) return true;
    runs->count++;
    return runs->recover || runs->count < 8;
}

static bool launch_play_lock(const char *folder, NkFileLock *lock) {
    char path[NK_MAX_PATH];
    return launch_join_path(folder, "miss.lock", path, sizeof(path)) &&
           nk_platform_file_lock_acquire(lock, path, 0);
}

/* A surviving game inherits either the shared stick lock or the run lock.
   Keep the latter through review so another launcher cannot start recording. */
bool nk_launch_play_pending(const char *folder, NkFileLock *lock) {
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (!nk_platform_dir_exists(folder) || !launch_play_lock(folder, lock)) return false;
    PlayRuns runs = {folder, 0};
    if (nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) &&
        nk_memstick_layout_paths(saves, &paths) &&
        (nk_platform_path_missing(paths.lock) || nk_platform_file_lock_probe_existing(paths.lock, NULL)) &&
        nk_platform_list_files(folder, launch_count_run, &runs) && runs.count) return true;
    nk_platform_file_lock_release(lock);
    return false;
}

/* Never follow a link below the private root when collecting play evidence. */
bool nk_launch_play_folder(const char *root, const char *disc_id, char out[NK_MAX_PATH]) {
    char disc[NK_MAX_DISC_ID_LEN + 8];
    if (!root || !*root || !nk_title_manifest_package_dir_name(disc_id, NULL, disc, sizeof(disc)))
        return false;
    const char *parts[] = {"cache", "bringup", disc};
    int n = snprintf(out, NK_MAX_PATH, "%s", root);
    for (size_t i = 0; i < 3; i++) {
        if (n < 0 || n >= NK_MAX_PATH) return false;
        int w = snprintf(out + n, NK_MAX_PATH - n, "%c%s", nk_platform_path_separator(), parts[i]);
        if (w < 0 || w >= NK_MAX_PATH - n) return false;
        n += w;
        NkEntryKind kind = nk_platform_inspect_entry(out, &(uint64_t){0});
        if (kind != NK_ENTRY_DIRECTORY && kind != NK_ENTRY_MISSING) return false;
    }
    return true;
}

/* The title's code-capture folder (#1933), <user_data_root>/cache/bringup/<DISC>/captures, the
   folder `nk_cli.py bringup` reads (bringup_capture_dir). False, with `out_path` empty, when the
   session has no per-user data directory or no PSP disc ID, or the path does not fit. */
static bool launch_code_capture_dir(const NkLaunchSession *session, char *out_path,
                                    size_t out_size) {
    if (!out_path || out_size == 0u) return false;
    out_path[0] = '\0';
    char disc[NK_MAX_DISC_ID_LEN + 8];
    if (!session->user_data_root[0] ||
        !nk_title_manifest_package_dir_name(session->disc_id, NULL, disc, sizeof(disc))) {
        return false;
    }
    char sep = nk_platform_path_separator();
    int written = snprintf(out_path, out_size, "%s%ccache%cbringup%c%s%ccaptures",
                           session->user_data_root, sep, sep, sep, disc, sep);
    if (written < 0 || (size_t)written >= out_size) {
        out_path[0] = '\0';
        return false;
    }
    return true;
}

/* Build the UMD ISO route's disc path; Memory Stick launches need their own
   route-specific path and must not reuse this synthesized prefix. */
static bool launch_boot_path_env(const char *selected_executable,
                                 char *out_env, size_t out_size) {
    if (!selected_executable || !selected_executable[0] || !out_env || out_size == 0u ||
        strcmp(selected_executable, ".") == 0 || strcmp(selected_executable, "..") == 0) {
        return false;
    }
    for (const unsigned char *ch = (const unsigned char *)selected_executable;
         *ch; ++ch) {
        if (*ch < 0x20u || *ch == '/' || *ch == '\\' || *ch == ':') return false;
    }
    int written = snprintf(out_env, out_size,
                           "SR_BOOT_PATH=disc0:/PSP_GAME/SYSDIR/%s",
                           selected_executable);
    return written > 0 && (size_t)written < out_size;
}

static bool launch_store_existing(const char *candidate, bool directory,
                                  char *out_path, size_t out_size) {
    if (!candidate || !out_path || out_size == 0) return false;
    if (directory ? !nk_platform_dir_exists(candidate)
                  : !nk_platform_file_exists(candidate)) return false;
    char absolute[NK_MAX_PATH * 2];
    if (nk_platform_absolute_path(candidate, absolute, sizeof(absolute))) {
        if (strlen(absolute) >= out_size) return false;
        safe_copy_path(out_path, out_size, absolute);
    } else {
        if (strlen(candidate) >= out_size) return false;
        safe_copy_path(out_path, out_size, candidate);
    }
    return out_path[0] != '\0';
}

static bool launch_find_staged_executable(const NkGameEntry *game,
                                          char *out_path, size_t out_size) {
    if (!game || !game->prepared_root[0] || !out_path || out_size == 0) return false;
    char candidate[NK_MAX_PATH * 2];
    if (launch_join_path(game->prepared_root, "EBOOT.BIN",
                         candidate, sizeof(candidate)) &&
        launch_store_existing(candidate, false, out_path, out_size)) return true;
    if (launch_join_path(game->prepared_root, "PSP_GAME/SYSDIR/EBOOT.BIN",
                         candidate, sizeof(candidate)) &&
        launch_store_existing(candidate, false, out_path, out_size)) return true;
    return false;
}

static bool launch_find_existing_directory(const char *base, const char *relative,
                                           char *out_path, size_t out_size) {
    char candidate[NK_MAX_PATH * 2];
    return launch_join_path(base, relative, candidate, sizeof(candidate)) &&
           launch_store_existing(candidate, true, out_path, out_size);
}

static bool launch_parent_directory(const char *path, char *out_path, size_t out_size) {
    if (!path || !path[0] || !out_path || out_size == 0) return false;
    size_t len = strlen(path);
    if (len >= out_size) return false;
    memcpy(out_path, path, len + 1u);
    while (len > 1u && (out_path[len - 1u] == '/' || out_path[len - 1u] == '\\')) {
        if (len == 3u && out_path[1] == ':') break;
        out_path[--len] = '\0';
    }
    size_t split = len;
    while (split > 0u && out_path[split - 1u] != '/' && out_path[split - 1u] != '\\') split--;
    if (split == 0u) return false;
    if (split == 1u || (split == 3u && out_path[1] == ':')) {
        out_path[split] = '\0';
    } else {
        out_path[split - 1u] = '\0';
    }
    return true;
}

/* The folder this program is in. A release keeps the fonts there that its demos share (#5987). */
static bool launch_program_folder(char *out_path, size_t out_size) {
    char program[NK_MAX_PATH];
    return nk_platform_get_executable_path(program, sizeof(program)) &&
           launch_parent_directory(program, out_path, out_size);
}

/* Resolve validated roots relative to the parent of SR_DATAROOT and encode the
 * narrow process transport consumed by HLE. The bounded tab-delimited row is
 * host path, mount, precedence, primary-root skip flag, exclusion count, then
 * relative exclusion paths. */
static bool launch_resolve_loose_content_roots(
    const NkTitleEntry *entry,
    const char *data_root,
    char *out_value,
    size_t out_size
) {
    if (!out_value || out_size == 0) return false;
    out_value[0] = '\0';
    if (!entry || entry->loose_content_root_count == 0) return true;
    if (!entry->loose_content_roots || entry->loose_content_root_count < 0 ||
        entry->loose_content_root_count > NK_TITLE_MAX_LOOSE_CONTENT_ROOTS ||
        !data_root || !data_root[0]) return false;

    char anchor[NK_MAX_PATH * 2];
    if (!launch_parent_directory(data_root, anchor, sizeof(anchor))) return false;
    size_t used = 0;
    for (int i = 0; i < entry->loose_content_root_count; i++) {
        const NkLooseContentRoot *binding = &entry->loose_content_roots[i];
        if (!binding->root || !binding->mount || binding->precedence > 65535u ||
            binding->exclude_count < 0 ||
            binding->exclude_count > NK_TITLE_MAX_LOOSE_CONTENT_EXCLUDES ||
            (binding->exclude_count != 0 && !binding->exclude)) return false;
        char candidate[NK_MAX_PATH * 2];
        char absolute[NK_MAX_PATH * 2];
        if (strcmp(binding->root, ".") == 0) {
            safe_copy_path(candidate, sizeof(candidate), anchor);
        } else if (!launch_join_path(anchor, binding->root, candidate, sizeof(candidate))) {
            return false;
        }
        if (!launch_store_existing(candidate, true, absolute, sizeof(absolute))) return false;
        if (strchr(absolute, '\t') || strchr(absolute, '\n') || strchr(binding->mount, '\t') ||
            strchr(binding->mount, '\n')) return false;
        int written = snprintf(out_value + used, out_size - used, "%s\t%s\t%u\t%u\t%d",
                               absolute, binding->mount, (unsigned)binding->precedence,
                               binding->skip_primary_root ? 1u : 0u,
                               binding->exclude_count);
        if (written < 0 || (size_t)written >= out_size - used) return false;
        used += (size_t)written;
        for (int exclude_index = 0; exclude_index < binding->exclude_count; exclude_index++) {
            const char *exclude = binding->exclude[exclude_index];
            if (!exclude || strchr(exclude, '\t') || strchr(exclude, '\n') || used >= out_size)
                return false;
            written = snprintf(out_value + used, out_size - used, "\t%s", exclude);
            if (written < 0 || (size_t)written >= out_size - used) return false;
            used += (size_t)written;
        }
        if (used + 1u >= out_size) return false;
        out_value[used++] = '\n';
        out_value[used] = '\0';
    }
    return true;
}

/* Whether a file can be made in the folder `path`: one is made and removed again. */
static bool dir_takes_a_file(const char *path) {
    char probe[NK_MAX_PATH * 2];
    int w = snprintf(probe, sizeof(probe), "%s%c.nk_write_probe", path, nk_platform_path_separator());
    if (w <= 0 || (size_t)w >= sizeof(probe)) return false;

    /* The probe lives under a user profile that may hold non-ASCII
     * characters, so it goes through the UTF-8 file primitive: a narrow
     * fopen would report the one writable location this check exists to find
     * as unwritable. */
    FILE *f = nk_fopen_utf8(probe, "wb");
    if (!f) return false;
    fclose(f);
    nk_remove_utf8(probe);
    return true;
}

/* Confirm a directory exists and can actually be written to.
 *
 * nk_platform_dir_exists answers a different question: a directory under
 * Program Files or /usr/lib exists and is still unwritable for the user the
 * runtime runs as. Save data that silently fails to persist is worse than a
 * launch that reports it has nowhere to write, so this probes for real. */
static bool ensure_writable_dir(const char *path) {
    if (!path || !*path) return false;
    if (!nk_platform_dir_exists(path) && !nk_platform_mkdir_p(path)) return false;
    return dir_takes_a_file(path);
}

/* One rule for every Memory Stick candidate: the directory is created or found
 * writable, then stored absolute. The child starts in the session's working
 * directory, not the launcher's, so a relative root would name another folder
 * there; a candidate whose absolute form cannot be formed or does not fit is
 * not usable, and out_path is left as it was. */
static bool launch_store_writable_dir(const char *candidate, char *out_path,
                                      size_t out_size) {
    if (!candidate || !candidate[0] || !out_path || out_size == 0u) return false;
    if (!ensure_writable_dir(candidate)) return false;
    char absolute[NK_MAX_PATH * 2];
    if (!nk_platform_absolute_path(candidate, absolute, sizeof(absolute)) ||
        strlen(absolute) >= out_size) {
        return false;
    }
    safe_copy_path(out_path, out_size, absolute);
    return true;
}

NkMemstickRootVerdict nk_launch_memstick_root_verdict(NkMemstickRootOrigin origin, bool resolved,
                                                      NkVolumeKind kind, bool is_volume_root) {
    const bool named = origin == NK_MEMSTICK_ROOT_EXPLICIT;
    if (!resolved) return named ? NK_MEMSTICK_ROOT_REFUSED_UNRESOLVED : NK_MEMSTICK_ROOT_ALLOWED;
    if (is_volume_root) return NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT;
    if (!named) return NK_MEMSTICK_ROOT_ALLOWED;
    switch (kind) {
        case NK_VOLUME_FIXED:
        case NK_VOLUME_NOT_CHECKED: return NK_MEMSTICK_ROOT_ALLOWED;
        case NK_VOLUME_REMOVABLE:   return NK_MEMSTICK_ROOT_REFUSED_REMOVABLE;
        case NK_VOLUME_REMOTE:      return NK_MEMSTICK_ROOT_REFUSED_REMOTE;
        default:                    return NK_MEMSTICK_ROOT_REFUSED_OTHER_VOLUME;
    }
}

/* Cuts `path` back to its parent folder, in place. A root stays whole ("/", "C:\", "\\?\C:\"),
 * a UNC or extended path ends at its share or drive, and a lone relative name becomes ".".
 * False when there is no parent left to try. */
static bool launch_cut_to_parent(char *path) {
    const size_t length = strlen(path);
    size_t end = length;
    while (end > 1u && nk_platform_is_path_separator(path[end - 1u])) end--;
    size_t cut = end;
    while (cut > 0u && !nk_platform_is_path_separator(path[cut - 1u])) cut--;
    if (cut == 0u) {
        if ((end == 1u && path[0] == '.') || memchr(path, ':', end) != NULL) return false;
        path[0] = '.';
        path[1] = '\0';
        return true;
    }
    size_t keep = cut - 1u;
    while (keep > 0u && nk_platform_is_path_separator(path[keep - 1u])) keep--;
    if (keep == 0u || path[keep - 1u] == ':') keep = cut;
    if (keep >= length) return false;
    path[keep] = '\0';
    if (nk_platform_is_path_separator(path[0]) && nk_platform_is_path_separator(path[1])) {
        const char *rest = path + 2;
        while (*rest && !nk_platform_is_path_separator(*rest)) rest++;
        if (*rest == '\0') return false; /* "\\server", "\\?" or "\\": no folder */
    }
    return true;
}

/* The reason= word of the MEMSTICK_ROOT_REFUSED log line. Lowercase like the player's other
 * reason= values: these words name a log detail, not a problem-report code, and an uppercase
 * literal in this file is read as one (tools/test_failure_codes.py). */
static const char *launch_memstick_verdict_reason(NkMemstickRootVerdict verdict) {
    switch (verdict) {
        case NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT:  return "volume_root";
        case NK_MEMSTICK_ROOT_REFUSED_REMOVABLE:    return "removable";
        case NK_MEMSTICK_ROOT_REFUSED_REMOTE:       return "remote";
        case NK_MEMSTICK_ROOT_REFUSED_OTHER_VOLUME: return "other_volume";
        case NK_MEMSTICK_ROOT_REFUSED_UNRESOLVED:   return "unresolved";
        default:                                    return "allowed";
    }
}

#if defined(NK_LAUNCH_TEST_SEAMS) || defined(NK_PLAYER_STATE_TEST_SEAMS)
static const char *s_test_memstick_volume_root;

void nk_launch_test_set_memstick_volume_root(const char *path) {
    s_test_memstick_volume_root = path;
}
#endif

/* Applies nk_launch_memstick_root_verdict to a Memory Stick root candidate before anything is
 * created or written through it (#3739). A candidate that does not exist yet is judged by its
 * nearest existing folder, resolved through links, junctions and subst drives. On refusal
 * last_error tells the user what to choose instead, a MEMSTICK_ROOT_REFUSED line goes to the
 * log, and false is returned. */
static bool launch_memstick_root_allowed(NkLaunchSession *session, const char *candidate,
                                         NkMemstickRootOrigin origin) {
    char probe[NK_MAX_PATH * 2];
    char resolved[NK_MAX_PATH * 2];
    NkVolumeKind kind = NK_VOLUME_OTHER;
    bool is_root = false;
    bool found = false;
    bool is_candidate = true;
    resolved[0] = '\0';
    if (!nk_platform_absolute_path(candidate, probe, sizeof(probe))) {
        size_t length = strlen(candidate);
        if (length >= sizeof(probe)) length = 0u;
        memcpy(probe, candidate, length);
        probe[length] = '\0';
    }
    while (probe[0] != '\0') {
#if defined(NK_LAUNCH_TEST_SEAMS) || defined(NK_PLAYER_STATE_TEST_SEAMS)
        if (s_test_memstick_volume_root && strcmp(probe, s_test_memstick_volume_root) == 0) {
            found = is_root = true;
            kind = NK_VOLUME_FIXED;
            safe_copy_path(resolved, sizeof(resolved), probe);
            break;
        }
#endif
        if (nk_platform_volume_info(probe, &kind, &is_root, resolved, sizeof(resolved))) {
            found = true;
            break;
        }
        if (!launch_cut_to_parent(probe)) break;
        is_candidate = false;
    }
    /* A folder still to be made below an existing one is never a volume's top folder. */
    const NkMemstickRootVerdict verdict = nk_launch_memstick_root_verdict(
        origin, found, kind, found && is_candidate && is_root);
    if (verdict == NK_MEMSTICK_ROOT_ALLOWED) return true;

    const bool named = origin == NK_MEMSTICK_ROOT_EXPLICIT;
    const char *what = named ? "SR_MEMSTICK names" : "The save folder Nakagawa chose for this game is";
    const char *fix = named
        ? "Nothing was written there. Unset SR_MEMSTICK, or set it to a folder of its own on "
          "this device's own disk, such as a new folder in your Documents."
        : "Nothing was written there. Move Nakagawa, or its data folder, into a folder of its "
          "own on this device's own disk and start the game again.";
    const char *where = "";
    switch (verdict) {
        case NK_MEMSTICK_ROOT_REFUSED_VOLUME_ROOT:
            where = "the top folder of a whole drive or volume, not a folder of its own";
            break;
        case NK_MEMSTICK_ROOT_REFUSED_REMOVABLE:
            where = "a folder on a removable drive: a USB stick, or a card such as a PSP Memory "
                    "Stick or an SD card. Nakagawa never uses a real card as its emulated Memory "
                    "Stick";
            break;
        case NK_MEMSTICK_ROOT_REFUSED_REMOTE:
            where = "a folder on a network drive or share. Nakagawa keeps its emulated Memory "
                    "Stick on this device";
            break;
        case NK_MEMSTICK_ROOT_REFUSED_OTHER_VOLUME:
            where = "a folder on a drive that is not this device's own disk (a CD or DVD "
                    "drive, or a drive whose type Windows could not tell)";
            break;
        default:
            where = "a folder whose drive could not be checked: no part of its path could be "
                    "found";
            break;
    }
    snprintf(session->last_error, sizeof(session->last_error),
             "Emulated Memory Stick folder refused: %.600s. %s %s. %s",
             candidate, what, where, fix);
    fprintf(stderr, "[LAUNCH] MEMSTICK_ROOT_REFUSED reason=%s origin=%s path=%.600s "
                    "resolved=%.600s\n",
            launch_memstick_verdict_reason(verdict), named ? "SR_MEMSTICK" : "derived",
            candidate, found ? resolved : "(none)");
    return false;
}

/* A Memory Stick root candidate inside Nakagawa's own folders: checked
 * (NK_MEMSTICK_ROOT_DERIVED), then stored when it is writable. False only when the check
 * refuses it, with last_error set; an unwritable candidate leaves memstick_root empty for the
 * next one. */
static bool launch_store_derived_memstick(NkLaunchSession *session, const char *candidate) {
    if (!launch_memstick_root_allowed(session, candidate, NK_MEMSTICK_ROOT_DERIVED)) return false;
    (void)launch_store_writable_dir(candidate, session->memstick_root,
                                    sizeof(session->memstick_root));
    return true;
}

/* #366: nk_launch.c binds the shared contract's name sources onto the
 * validated catalog entry through GENERATED index macros only
 * (NK_LAUNCH_NAME_SOURCE_<SOURCE>_INDEX, emitted by title_catalog_codegen.py
 * from tools/nk_core/launcher.py: NAME_SOURCES). A planner-side reorder
 * changes those indices and native ordering follows mechanically; losing a
 * required source, growing NAME_SOURCES, or aliasing two sources onto one
 * slot fails compilation instead of silently inventing an ordering. Extend
 * this mapping when NAME_SOURCES grows. */
#if NK_LAUNCH_NAME_SOURCE_COUNT != 2
#error "nk_launch.c maps (game_name, title_id); extend it when NAME_SOURCES grows"
#endif
#ifndef NK_LAUNCH_NAME_SOURCE_GAME_NAME_INDEX
#error "generated NAME_SOURCES lost 'game_name'; nk_launch.c cannot bind name sources"
#endif
#ifndef NK_LAUNCH_NAME_SOURCE_TITLE_ID_INDEX
#error "generated NAME_SOURCES lost 'title_id'; nk_launch.c cannot bind name sources"
#endif
#if NK_LAUNCH_NAME_SOURCE_GAME_NAME_INDEX >= NK_LAUNCH_NAME_SOURCE_COUNT || \
    NK_LAUNCH_NAME_SOURCE_TITLE_ID_INDEX >= NK_LAUNCH_NAME_SOURCE_COUNT || \
    NK_LAUNCH_NAME_SOURCE_GAME_NAME_INDEX == NK_LAUNCH_NAME_SOURCE_TITLE_ID_INDEX
#error "generated name-source indices are out of range or alias one another"
#endif

static void launch_bind_name_sources(
    const char *game_name,
    const char *title_id,
    const char *names[NK_LAUNCH_NAME_SOURCE_COUNT]
) {
    for (size_t i = 0; i < NK_LAUNCH_NAME_SOURCE_COUNT; i++) names[i] = NULL;
    names[NK_LAUNCH_NAME_SOURCE_GAME_NAME_INDEX] = game_name;
    names[NK_LAUNCH_NAME_SOURCE_TITLE_ID_INDEX] = title_id;
}

/* Select the ONE validated catalog entry that a session's identity names.
 *
 * disc_id and title_id, when both present, must agree on the same entry. A
 * half-resolved pair (one side names a catalog title, the other does not) or
 * a pair that resolves to two different titles is a session identity
 * disagreement and is rejected: letting one side win would pair a runtime
 * and addresses from one title with session data from another. An identity
 * that resolves to no catalog entry fails closed with the same diagnostic
 * the launch path has always reported for unknown titles. */
static bool launch_select_entry(const NkGameEntry *game,
                                NkTitleEntrySnapshot *out_snapshot,
                                char *error_message,
                                size_t error_message_size) {
    if (out_snapshot) memset(out_snapshot, 0, sizeof(*out_snapshot));
    if (!out_snapshot) return false;
    NkTitleEntrySnapshot by_disc = {0};
    NkTitleEntrySnapshot by_id = {0};
    NkTitleEntrySnapshot *chosen = NULL;
    if (!game) {
        launch_error(error_message, error_message_size,
                     "launch identity received invalid arguments");
        return false;
    }
    if (game->disc_id[0]) {
        (void)nk_title_catalog_find_by_disc_id(game->disc_id, &by_disc);
    }
    if (game->title_id[0]) {
        (void)nk_title_catalog_find_by_id(game->title_id, &by_id);
    }

    if (game->disc_id[0] && game->title_id[0]) {
        if (by_disc.owned_storage && by_id.owned_storage) {
            if (by_disc.entry.id && by_id.entry.id &&
                strcmp(by_disc.entry.id, by_id.entry.id) == 0) {
                chosen = &by_disc;
            } else {
                if (error_message && error_message_size > 0) {
                    snprintf(error_message, error_message_size,
                             "Session identity disagreement: disc_id '%.16s' resolves "
                             "to title '%.64s' but title_id '%.64s' resolves to title "
                             "'%.64s'",
                             game->disc_id, by_disc.entry.id ? by_disc.entry.id : "(none)",
                             game->title_id, by_id.entry.id ? by_id.entry.id : "(none)");
                }
                goto failed;
            }
        } else if (by_disc.owned_storage) {
            if (error_message && error_message_size > 0) {
                snprintf(error_message, error_message_size,
                         "Session identity disagreement: disc_id '%.16s' resolves "
                         "to title '%.64s' but title_id '%.64s' does not name a "
                         "catalog title",
                         game->disc_id, by_disc.entry.id ? by_disc.entry.id : "(none)",
                         game->title_id);
            }
            goto failed;
        } else if (by_id.owned_storage) {
            if (error_message && error_message_size > 0) {
                snprintf(error_message, error_message_size,
                         "Session identity disagreement: title_id '%.64s' resolves "
                         "to title '%.64s' but disc_id '%.16s' does not name a "
                         "catalog disc",
                         game->title_id,
                         by_id.entry.id ? by_id.entry.id : "(none)",
                         game->disc_id);
            }
            goto failed;
        }
    } else if (by_disc.owned_storage) {
        chosen = &by_disc;
    } else if (by_id.owned_storage) {
        chosen = &by_id;
    }

    if (chosen) {
        *out_snapshot = *chosen;
        memset(chosen, 0, sizeof(*chosen));
        nk_title_catalog_snapshot_release(&by_disc);
        nk_title_catalog_snapshot_release(&by_id);
        return true;
    }

    /* No validated identity: the historic unknown-title diagnostic, unchanged. */
    if (error_message && error_message_size > 0) {
        snprintf(error_message, error_message_size,
                 "No catalog entry describes this title (disc_id=%.16s title_id=%.32s)",
                 game->disc_id, game->title_id);
    }
failed:
    nk_title_catalog_snapshot_release(&by_disc);
    nk_title_catalog_snapshot_release(&by_id);
    return false;
}

/* The executable's final two path components must BE the selected title's own
 * identity: <name>/<name>[.exe] for one of the entry's contract name sources.
 * This is the pre-spawn identity binding: a runtime produced for title A must
 * not launch as title B merely because its path exists. */
static bool launch_executable_bound_to_entry(const char *exe_path,
                                             const NkTitleEntry *entry) {
    char work[NK_MAX_PATH * 2];
    char expected[NK_MAX_PATH];
    char *file_sep = NULL;
    char *dir_sep = NULL;
    char *p;
    size_t len;
    const char *names[NK_LAUNCH_NAME_SOURCE_COUNT];

    if (!exe_path || !exe_path[0] || !entry) return false;
    snprintf(work, sizeof(work), "%s", exe_path);
    len = strlen(work);
    while (len > 1 && (work[len - 1] == '/' || work[len - 1] == '\\')) {
        work[--len] = '\0';
    }
    for (p = work; *p; p++) {
        if (*p == '/' || *p == '\\') file_sep = p;
    }
    if (!file_sep) return false;
    *file_sep = '\0';
    for (p = work; *p; p++) {
        if (*p == '/' || *p == '\\') dir_sep = p;
    }
    {
        const char *file_name = file_sep + 1;
        const char *dir_name = dir_sep ? dir_sep + 1 : work;
        if (!dir_name[0] || !file_name[0]) return false;
        launch_bind_name_sources(entry->game_name, entry->id, names);
        for (size_t i = 0; i < NK_LAUNCH_NAME_SOURCE_COUNT; i++) {
            const char *name = names[i];
            if (!name || !name[0]) continue;
            if (strcmp(dir_name, name) != 0) continue;
            if (strcmp(file_name, name) == 0) return true;
            snprintf(expected, sizeof(expected), "%s.exe", name);
            if (strcmp(file_name, expected) == 0) return true;
        }
    }
    return false;
}

/* Resolve the SELECTED TITLE's own runtime executable under `root`.
 *
 * Every candidate comes from the generated shared contract
 * (nk_launch_exe_candidates, projected from tools/nk_core/launcher.py by
 * tools/title_catalog_codegen.py) instantiated with the validated catalog
 * entry's game_name and title id in the contract's name-source order. `root`
 * is a directory by contract. There is no sibling-title, retail-title, or
 * other rescue path: a stale build of a different title in this workspace is
 * irrelevant, and an unresolved runtime is an honest missing-runtime error.
 */
static bool find_candidate_executable(
    const char *root,
    const char *game_name,
    const char *title_id,
    char *out_path,
    size_t max_len
) {
    char sep;
    char rel[NK_MAX_PATH];
    char cand[NK_MAX_PATH * 2];
    const char *names[NK_LAUNCH_NAME_SOURCE_COUNT];

    if (!root || !root[0] || !out_path || max_len == 0) return false;
    sep = nk_platform_path_separator();
    launch_bind_name_sources(game_name, title_id, names);
    for (size_t ni = 0; ni < NK_LAUNCH_NAME_SOURCE_COUNT; ni++) {
        const char *name = names[ni];
        if (!name || !name[0]) continue;
        for (int ci = 0; ci < NK_LAUNCH_EXE_CANDIDATE_COUNT; ci++) {
            int rw = snprintf(rel, sizeof(rel), nk_launch_exe_candidates[ci],
                              name, name);
            if (rw <= 0 || (size_t)rw >= sizeof(rel)) continue;
            for (int k = 0; k < rw; k++) {
                if (rel[k] == '/') rel[k] = sep;
            }
            int w = snprintf(cand, sizeof(cand), "%s%c%s", root, sep, rel);
            if (w <= 0 || (size_t)w >= sizeof(cand) || (size_t)w >= max_len) continue;
            if (nk_platform_file_exists(cand)) {
                memcpy(out_path, cand, (size_t)w + 1u);
                return true;
            }
        }
    }
    return false;
}

/* The root a NULL or empty caller root stands for: the per-user data
 * directory, or "." when the platform cannot name one. The readiness probes
 * (nk_launch_runtime_available, nk_launch_runtime_package_available) and
 * nk_launch_prepare_session all resolve it here, so readiness looks where the
 * launch looks. */
static const char *launch_effective_root(const char *root, char *buffer, size_t buffer_size) {
    if (root && *root) return root;
    if (nk_platform_get_app_data_dir(buffer, buffer_size)) return buffer;
    return ".";
}

/* True, with `root` copied to out_root, when <root>/font is a folder. */
static bool launch_project_font_root_at(const char *root, char *out_root, size_t out_size) {
    char font_dir[NK_MAX_PATH * 2];
    if (!root || !root[0]) return false;
    int written = snprintf(font_dir, sizeof(font_dir), "%s%c%s", root,
                           nk_platform_path_separator(), NK_FONT_PROJECT_SUBDIR);
    if (written <= 0 || (size_t)written >= sizeof(font_dir) || !nk_platform_dir_exists(font_dir)) {
        return false;
    }
    written = snprintf(out_root, out_size, "%s", root);
    return written > 0 && (size_t)written < out_size;
}

bool nk_launch_project_font_root(const char *asset_root, const char *bundled_root,
                                 char *out_root, size_t out_size) {
    if (!out_root || out_size == 0) return false;
    out_root[0] = '\0';
    if (launch_project_font_root_at(asset_root, out_root, out_size) ||
        launch_project_font_root_at(bundled_root, out_root, out_size)) {
        return true;
    }
    out_root[0] = '\0';
    return false;
}

static NkLaunchDataRootStatus launch_resolve_data_root(
    const NkGameEntry *game,
    const NkTitleEntry *entry,
    const char *runtime_root,
    char *resolved_path,
    size_t resolved_path_size
) {
    char local_resolved[NK_MAX_PATH];
    char *out = resolved_path;
    size_t out_size = resolved_path_size;
    if (!out || out_size == 0) {
        out = local_resolved;
        out_size = sizeof(local_resolved);
    }
    if (resolved_path && resolved_path_size) resolved_path[0] = '\0';
    if (!game || !entry) return NK_LAUNCH_DATA_ROOT_INVALID;
    if (!entry->data_root || !entry->data_root[0]) {
        return NK_LAUNCH_DATA_ROOT_NOT_REQUIRED;
    }

    if (game->assets_staged && game->prepared_root[0] &&
        launch_find_existing_directory(game->prepared_root, entry->data_root,
                                       out, out_size)) {
        return NK_LAUNCH_DATA_ROOT_READY;
    }
    if (runtime_root && runtime_root[0] &&
        launch_find_existing_directory(runtime_root, entry->data_root,
                                       out, out_size)) {
        return NK_LAUNCH_DATA_ROOT_READY;
    }

    if (game->iso_path[0]) {
        char iso_dir[NK_MAX_PATH * 2];
        char usrdir[NK_MAX_PATH * 2];
        char candidate[NK_MAX_PATH * 3];
        if (launch_parent_directory(game->iso_path, iso_dir, sizeof(iso_dir)) &&
            launch_join_path(iso_dir, "EXTRACTED/PSP_GAME/USRDIR",
                             usrdir, sizeof(usrdir)) &&
            launch_join_path(usrdir, entry->data_root,
                             candidate, sizeof(candidate)) &&
            launch_store_existing(candidate, true, out, out_size)) {
            return NK_LAUNCH_DATA_ROOT_READY;
        }
    }
    return NK_LAUNCH_DATA_ROOT_MISSING;
}

static void launch_describe_missing_data_root(
    const NkTitleEntry *entry,
    char *reason,
    size_t reason_size
) {
    if (!reason || reason_size == 0) return;
    snprintf(reason, reason_size,
             "This game needs its data folder, but '%s' was not found beside its staged files, in the runtime data folder, or under the extracted disc folder. Add the game's data files and try again.",
             entry && entry->data_root ? entry->data_root : "(missing)");
}

NkLaunchDataRootStatus nk_launch_game_data_root_status(
    const char *runtime_root,
    const NkGameEntry *game,
    char *resolved_path,
    size_t resolved_path_size,
    char *reason,
    size_t reason_size
) {
    if (resolved_path && resolved_path_size) resolved_path[0] = '\0';
    if (reason && reason_size) reason[0] = '\0';
    if (!game) {
        launch_error(reason, reason_size, "Library entry is missing.");
        return NK_LAUNCH_DATA_ROOT_INVALID;
    }

    char default_root[NK_MAX_PATH];
    const char *root = launch_effective_root(runtime_root, default_root, sizeof(default_root));

    NkTitleEntrySnapshot snapshot = {0};
    char identity_error[512] = "";
    bool selected = false;
    if (game->is_experimental) {
        char profile_hash[65];
        /* This answers only whether a declared data root is present. Full
         * source/artifact validation stays in prepare and the pre-spawn gate;
         * a library display must not hash every game to ask about its folder. */
        selected = nk_title_manifest_read_package_title_for_display(
            root, game->disc_id, game->enhancement_package_id, game->title_id,
            SR_CPUSTATE_ABI_VERSION, &snapshot, identity_error, sizeof(identity_error));
        if (!selected) {
            selected = nk_title_manifest_read_experimental_profile(
                root, game->disc_id, game->title_id, game->selected_executable,
                &snapshot, profile_hash, identity_error, sizeof(identity_error));
        }
    } else {
        selected = launch_select_entry(game, &snapshot, identity_error,
                                       sizeof(identity_error));
    }
    if (!selected) {
        launch_error(reason, reason_size,
                     identity_error[0] ? identity_error : "Title profile is unavailable.");
        nk_title_catalog_snapshot_release(&snapshot);
        return NK_LAUNCH_DATA_ROOT_INVALID;
    }

    NkLaunchDataRootStatus status = launch_resolve_data_root(
        game, &snapshot.entry, root, resolved_path, resolved_path_size);
    if (status == NK_LAUNCH_DATA_ROOT_MISSING && reason && reason_size) {
        launch_describe_missing_data_root(&snapshot.entry, reason, reason_size);
    }
    nk_title_catalog_snapshot_release(&snapshot);
    return status;
}

bool nk_launch_runtime_available(const char *root, const char *title_id) {
    char resolved[NK_MAX_PATH];
    char default_root[NK_MAX_PATH];
    const char *effective_root = launch_effective_root(root, default_root, sizeof(default_root));
    NkTitleEntrySnapshot snapshot = {0};
    bool found = title_id && *title_id &&
        nk_title_catalog_find_by_id(title_id, &snapshot);
    bool available = found && find_candidate_executable(
        effective_root, snapshot.entry.game_name, snapshot.entry.id,
        resolved, sizeof(resolved));
    nk_title_catalog_snapshot_release(&snapshot);
    return available;
}

NkResult nk_launch_validate_staged_executable(const NkGameEntry *game,
                                              const NkTitleEntry *manifest,
                                              NkLaunchExecutableInfo *out_info,
                                              char *error_message,
                                              size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!game || !manifest || !out_info) {
        launch_error(error_message, error_message_size,
                     "staged executable validation received invalid arguments");
        return NK_ERROR_GENERIC;
    }
    if (manifest->bss_metadata_source &&
        strcmp(manifest->bss_metadata_source, "elf") != 0 &&
        strcmp(manifest->bss_metadata_source, "psp-header") != 0 &&
        strcmp(manifest->bss_metadata_source, "none") != 0) {
        launch_error(error_message, error_message_size,
                     "title manifest has an unsupported BSS metadata source");
        return NK_ERROR_INVALID_EXECUTABLE;
    }

    char path[NK_MAX_PATH];
    if (!launch_find_staged_executable(game, path, sizeof(path))) {
        launch_error(error_message, error_message_size,
                     "staged EBOOT.BIN was not found under the promoted game root");
        return NK_ERROR_FILE_NOT_FOUND;
    }
    int64_t raw_size = nk_platform_get_file_size(path);
    if (raw_size <= 0 || (uint64_t)raw_size > NK_LAUNCH_MAX_ELF_BYTES) {
        launch_error(error_message, error_message_size,
                     "staged EBOOT.BIN is empty or exceeds the executable size budget");
        return NK_ERROR_INVALID_EXECUTABLE;
    }

    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) {
        launch_error(error_message, error_message_size,
                     "staged EBOOT.BIN could not be opened for validation");
        return NK_ERROR_IO;
    }

    uint8_t header[0x80] = { 0 };
    size_t header_bytes = (uint64_t)raw_size < sizeof(header)
        ? (size_t)raw_size : sizeof(header);
    if (header_bytes < 52 || fread(header, 1, header_bytes, file) != header_bytes) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged EBOOT.BIN has a truncated executable header");
        return NK_ERROR_INVALID_EXECUTABLE;
    }

    /* Retail PSP EBOOT.BIN files are commonly ~PSP containers. Their inner
     * ELF is encrypted until the separate lawful decryption phase, so the
     * native launcher records the container boundary without pretending it
     * validated inner program headers. */
    if (memcmp(header, "~PSP", 4) == 0) {
        /* Offset 4 is the module attribute/version word, not a header length.
         * Validate the PSP fields that describe the in-memory module instead:
         * the segment count lives at 0x27, the aggregate BSS size at 0x38,
         * and the four segment memory sizes begin at 0x54. */
        if (header_bytes < 0x64 || header[0x27] == 0 || header[0x27] > 4) {
            fclose(file);
            launch_error(error_message, error_message_size,
                         "staged PSP executable container has an invalid segment table");
            return NK_ERROR_INVALID_EXECUTABLE;
        }
        uint64_t segment_memory = 0;
        for (unsigned i = 0; i < header[0x27]; i++) {
            uint32_t segment_size = launch_read_u32(header + 0x54 + i * 4u);
            if (segment_size == 0 || segment_size > NK_LAUNCH_MAX_ELF_BYTES ||
                segment_memory > NK_LAUNCH_MAX_ELF_BYTES - segment_size) {
                fclose(file);
                launch_error(error_message, error_message_size,
                             "staged PSP executable container has an invalid segment size");
                return NK_ERROR_INVALID_EXECUTABLE;
            }
            segment_memory += segment_size;
        }
        uint32_t bss_size = launch_read_u32(header + 0x38);
        if ((uint64_t)bss_size > segment_memory ||
            bss_size > NK_LAUNCH_MAX_ELF_BYTES) {
            fclose(file);
            launch_error(error_message, error_message_size,
                         "staged PSP executable container has invalid BSS metadata");
            return NK_ERROR_INVALID_EXECUTABLE;
        }
        out_info->is_psp_container = true;
        fclose(file);
        return NK_OK;
    }

    if (memcmp(header, "\x7f" "ELF", 4) != 0 || header[4] != 1 ||
        header[5] != 1 || header[6] != 1) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged executable is neither a PSP container nor ELF32 little-endian data");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    if (manifest->bss_metadata_source &&
        strcmp(manifest->bss_metadata_source, "psp-header") == 0) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "title manifest requires PSP-header BSS metadata, but staged input is a bare ELF");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    uint16_t elf_type = launch_read_u16(header + 16);
    uint16_t machine = launch_read_u16(header + 18);
    if ((elf_type != 2 && elf_type != 3) || machine != 8 ||
        launch_read_u32(header + 20) != 1 || launch_read_u16(header + 40) < 52) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged ELF must be an ET_EXEC/ET_DYN MIPS32 image");
        return NK_ERROR_INVALID_EXECUTABLE;
    }

    /* The PSP starts the executable at its module_start export, not at e_entry
       (sr_prx_start_entry in src/rt/prx_loader.h); the title manifest records that start entry. */
    uint32_t entry_point = 0;
    if (sr_prx_start_entry(launch_file_read, file, (uint64_t)raw_size, &entry_point) != NULL) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged ELF module info or export table is outside the file");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    uint32_t program_header_offset = launch_read_u32(header + 28);
    uint16_t program_header_size = launch_read_u16(header + 42);
    uint16_t program_header_count = launch_read_u16(header + 44);
    if (program_header_count == 0 || program_header_count > NK_LAUNCH_MAX_PROGRAM_HEADERS ||
        program_header_size < 32 || (entry_point & 3u) != 0) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged ELF has no usable program-header table");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    uint64_t table_size = (uint64_t)program_header_size * program_header_count;
    if (table_size > NK_LAUNCH_MAX_PH_TABLE_BYTES ||
        (uint64_t)program_header_offset > (uint64_t)raw_size ||
        table_size > (uint64_t)raw_size - program_header_offset) {
        fclose(file);
        launch_error(error_message, error_message_size,
                     "staged ELF program-header table is outside the file bounds");
        return NK_ERROR_INVALID_EXECUTABLE;
    }

    uint8_t *program_headers = (uint8_t *)malloc((size_t)table_size);
    uint32_t *load_starts = (uint32_t *)calloc(program_header_count, sizeof(*load_starts));
    uint32_t *load_ends = (uint32_t *)calloc(program_header_count, sizeof(*load_ends));
    NkResult result = NK_ERROR_INVALID_EXECUTABLE;
    if (!program_headers || !load_starts || !load_ends) {
        launch_error(error_message, error_message_size,
                     "out of memory while validating staged ELF program headers");
        result = NK_ERROR_OUT_OF_MEMORY;
        goto staged_elf_cleanup;
    }
    if (nk_fseek64(file, (int64_t)program_header_offset, SEEK_SET) != 0 ||
        fread(program_headers, 1, (size_t)table_size, file) != (size_t)table_size) {
        launch_error(error_message, error_message_size,
                     "staged ELF program-header table could not be read");
        goto staged_elf_cleanup;
    }

    uint64_t load_base = UINT64_MAX;
    uint64_t image_end = 0;
    uint64_t file_backed_end = 0;
    uint64_t bss_start = UINT64_MAX;
    uint64_t bss_end = 0;
    size_t load_count = 0;
    bool entry_in_executable_segment = false;
    for (uint16_t i = 0; i < program_header_count; i++) {
        const uint8_t *ph = program_headers + (size_t)i * program_header_size;
        uint32_t type = launch_read_u32(ph + 0);
        if (type != NK_ELF_PT_LOAD) continue;

        uint32_t source_offset = launch_read_u32(ph + 4);
        uint32_t virtual_address = launch_read_u32(ph + 8);
        uint32_t file_size = launch_read_u32(ph + 16);
        uint32_t memory_size = launch_read_u32(ph + 20);
        uint32_t flags = launch_read_u32(ph + 24);
        uint32_t alignment = launch_read_u32(ph + 28);
        if (memory_size == 0 || file_size > memory_size ||
            (uint64_t)source_offset > (uint64_t)raw_size ||
            (uint64_t)file_size > (uint64_t)raw_size - source_offset) {
            launch_error(error_message, error_message_size,
                         "staged ELF PT_LOAD has invalid file or memory bounds");
            goto staged_elf_cleanup;
        }
        uint64_t memory_end = (uint64_t)virtual_address + memory_size;
        /* Segment bytes are copied from source_offset, so the offset and the
           virtual address need not be congruent modulo the alignment. */
        if (memory_end > (uint64_t)UINT32_MAX ||
            (alignment > 1 && (alignment & (alignment - 1u)) != 0)) {
            launch_error(error_message, error_message_size,
                         "staged ELF PT_LOAD has invalid address or alignment geometry");
            goto staged_elf_cleanup;
        }
        if (load_count >= program_header_count) {
            launch_error(error_message, error_message_size,
                         "staged ELF contains too many load segments");
            goto staged_elf_cleanup;
        }
        load_starts[load_count] = virtual_address;
        load_ends[load_count] = (uint32_t)memory_end;
        load_count++;
        if ((uint64_t)virtual_address < load_base) load_base = virtual_address;
        if (memory_end > image_end) image_end = memory_end;
        uint64_t segment_file_end = (uint64_t)virtual_address + file_size;
        if (segment_file_end > file_backed_end) file_backed_end = segment_file_end;
        if (file_size < memory_size) {
            uint64_t segment_bss_start = (uint64_t)virtual_address + file_size;
            if (segment_bss_start < bss_start) bss_start = segment_bss_start;
            if (memory_end > bss_end) bss_end = memory_end;
        }
        if ((flags & NK_ELF_PF_X) != 0 && entry_point >= virtual_address &&
            (uint64_t)entry_point < memory_end) {
            entry_in_executable_segment = true;
        }
    }
    if (load_count == 0 || !entry_in_executable_segment) {
        launch_error(error_message, error_message_size,
                     load_count == 0 ? "staged ELF contains no PT_LOAD segments"
                                     : "staged ELF entry is not inside an executable PT_LOAD segment");
        goto staged_elf_cleanup;
    }
    for (size_t left = 0; left < load_count; left++) {
        for (size_t right = left + 1; right < load_count; right++) {
            if (load_starts[left] < load_ends[right] &&
                load_starts[right] < load_ends[left]) {
                launch_error(error_message, error_message_size,
                             "staged ELF PT_LOAD guest ranges overlap");
                goto staged_elf_cleanup;
            }
        }
    }
    if ((manifest->has_executable_base || manifest->executable_base != 0) &&
        load_base != manifest->executable_base) {
        launch_error(error_message, error_message_size,
                     "staged ELF load base does not match the title manifest");
        goto staged_elf_cleanup;
    }
    if ((manifest->has_executable_entry || manifest->executable_entry != 0) &&
        entry_point != manifest->executable_entry) {
        launch_error(error_message, error_message_size,
                     "staged ELF entry point does not match the title manifest");
        goto staged_elf_cleanup;
    }

    out_info->is_elf = true;
    out_info->entry_in_executable_segment = entry_in_executable_segment;
    out_info->has_bss = bss_start != UINT64_MAX;
    out_info->load_base = (uint32_t)load_base;
    out_info->image_end = (uint32_t)image_end;
    out_info->file_backed_end = (uint32_t)file_backed_end;
    out_info->bss_start = (uint32_t)(out_info->has_bss ? bss_start : image_end);
    out_info->bss_end = (uint32_t)(out_info->has_bss ? bss_end : image_end);
    out_info->program_header_count = program_header_count;
    out_info->load_segment_count = (uint16_t)load_count;
    result = NK_OK;

staged_elf_cleanup:
    free(load_ends);
    free(load_starts);
    free(program_headers);
    fclose(file);
    return result;
}

/* Resolve the SELECTED TITLE's own runtime image under `working_dir`.
 *
 * Order (shared with the Python planner, #366):
 *   1. the sibling of the resolved executable: <stem><IMAGE_SUFFIX>;
 *   2. the identity-derived build layouts from the generated contract,
 *      instantiated with the validated entry's name sources in order.
 *
 * There is no sibling-title image probe and no title-specific image
 * fallback: a selected title without its own image fails closed, because a
 * session started without --image exits through src/rt/driver.c's usage path.
 *
 * Only a dot in the FINAL path component can be an extension:
 * /opt/nakagawa.d/bin/my-title has a dot but no extension, and a leading
 * dot (.hidden) names the file rather than separating an extension. */
static bool find_candidate_image(
    const char *working_dir,
    const char *executable_path,
    const char *game_name,
    const char *title_id,
    char *out_path,
    size_t max_len
) {
    char cand[NK_MAX_PATH * 2];
    char rel[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    const char *names[NK_LAUNCH_NAME_SOURCE_COUNT];

    if (!out_path || max_len == 0) return false;

    /* 1. Alongside executable: <executable without extension><IMAGE_SUFFIX> */
    if (executable_path && *executable_path) {
        snprintf(cand, sizeof(cand), "%s", executable_path);
        char *base = strrchr(cand, '/');
        char *base_alt = strrchr(cand, sep);
        if (base_alt && (!base || base_alt > base)) base = base_alt;
        base = base ? base + 1 : cand;

        char *ext = strrchr(base, '.');
        char *suffix_at = NULL;
        if (ext && ext != base) {
            /* Windows executables carry .exe; replace whatever extension the
             * host uses so the sibling name matches the build's convention. */
            suffix_at = ext;
        } else {
            /* No extension: append directly. */
            suffix_at = cand + strlen(cand);
        }
        size_t used = (size_t)(suffix_at - cand);
        if (used + sizeof(NK_LAUNCH_IMAGE_SUFFIX) <= sizeof(cand)) {
            snprintf(suffix_at, sizeof(cand) - used, NK_LAUNCH_IMAGE_SUFFIX);
            if (nk_platform_file_exists(cand)) {
                if (strlen(cand) >= max_len) return false;
                snprintf(out_path, max_len, "%s", cand);
                return true;
            }
        }
    }

    /* 2. Identity-derived build layouts from the shared contract. */
    if (working_dir && working_dir[0]) {
        launch_bind_name_sources(game_name, title_id, names);
        for (size_t ni = 0; ni < NK_LAUNCH_NAME_SOURCE_COUNT; ni++) {
            const char *name = names[ni];
            if (!name || !name[0]) continue;
            for (int ci = 0; ci < NK_LAUNCH_IMAGE_CANDIDATE_COUNT; ci++) {
                int rw = snprintf(rel, sizeof(rel),
                                  nk_launch_image_candidates[ci], name, name);
                if (rw <= 0 || (size_t)rw >= sizeof(rel)) continue;
                for (int k = 0; k < rw; k++) {
                    if (rel[k] == '/') rel[k] = sep;
                }
                int w = snprintf(cand, sizeof(cand), "%s%c%s", working_dir,
                                 sep, rel);
                if (w > 0 && (size_t)w < sizeof(cand) &&
                    nk_platform_file_exists(cand)) {
                    if ((size_t)w >= max_len) return false;
                    snprintf(out_path, max_len, "%s", cand);
                    return true;
                }
            }
        }
    }

    return false;
}

bool nk_launch_runtime_package_available(const char *root, const char *title_id) {
    char default_root[NK_MAX_PATH];
    const char *effective_root = launch_effective_root(root, default_root, sizeof(default_root));
    NkTitleEntrySnapshot snapshot = {0};
    bool found = title_id && *title_id &&
        nk_title_catalog_find_by_id(title_id, &snapshot);
    const NkTitleEntry *entry = found ? &snapshot.entry : NULL;
    if (!entry || !entry->id || !*entry->id ||
        !entry->primary_disc_id || !*entry->primary_disc_id) {
        nk_title_catalog_snapshot_release(&snapshot);
        return false;
    }
    NkGameEntry game;
    memset(&game, 0, sizeof(game));
    snprintf(game.disc_id, sizeof(game.disc_id), "%s", entry->primary_disc_id);
    snprintf(game.title_id, sizeof(game.title_id), "%s", entry->id);
    nk_title_catalog_snapshot_release(&snapshot);
    return nk_launch_validate_runtime_package(
        effective_root, &game, NULL, NULL, 0
    ) == NK_RUNTIME_PACKAGE_OK;
}

static bool launch_package_directory_exists(const char *root, const char *disc_id) {
    if (!root || !disc_id || !*disc_id) return false;
    char relative[NK_MAX_DISC_ID_LEN + 32];
    char package_root[NK_MAX_PATH * 2];
    snprintf(relative, sizeof(relative), "packages%c%s",
             nk_platform_path_separator(), disc_id);
    return launch_join_path(root, relative, package_root, sizeof(package_root)) &&
           nk_platform_dir_exists(package_root);
}

bool nk_launch_package_dir_name(const NkGameEntry *game, char *out, size_t out_size) {
    if (out && out_size) out[0] = '\0';
    if (!game || !memchr(game->enhancement_package_id, '\0',
                         sizeof(game->enhancement_package_id))) {
        return false;
    }
    return nk_title_manifest_package_dir_name(game->disc_id, game->enhancement_package_id,
                                              out, out_size);
}

static bool launch_android_package(const char *inbox, const char *user_data_root,
                                   const NkGameEntry *game, bool replace, char *reason,
                                   size_t reason_size) {
    if (!game || !memchr(game->iso_path, '\0', sizeof(game->iso_path)) ||
        nk_platform_path_is_device(game->iso_path) ||
        !memchr(game->enhancement_package_id, '\0', sizeof(game->enhancement_package_id)) ||
        game->is_sample || game->is_showcase_package) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "ANDROID_IMPORT_NO_BUILD: An Android package requires a library disc with a valid "
            "source path.");
        return false;
    }
    return nk_title_manifest_install_android_package(
        inbox, user_data_root, game, SR_CPUSTATE_ABI_VERSION, nk_launch_android_declaration_problem,
        replace, reason, reason_size);
}

bool nk_launch_import_android_package(const char *inbox, const char *user_data_root,
                                      const NkGameEntry *game, char *reason, size_t reason_size) {
    return launch_android_package(inbox, user_data_root, game, false, reason, reason_size);
}

bool nk_launch_replace_android_package(const char *inbox, const char *user_data_root,
                                       const NkGameEntry *game, char *reason, size_t reason_size) {
    return launch_android_package(inbox, user_data_root, game, true, reason, reason_size);
}

NkRuntimePackageStatus nk_launch_validate_runtime_package(
    const char *user_data_root,
    const NkGameEntry *game,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
) {
    if (!game) {
        if (reason && reason_size) snprintf(reason, reason_size, "Library entry is missing.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    /* Catalog-discovered showcase packages validate against their compiled
       inputs. Their companion ISO is generated with the package and does not
       need a per-user source-media identity. Other samples and library entries
       retain the live-media identity check. */
    if (!memchr(game->enhancement_package_id, '\0', sizeof(game->enhancement_package_id))) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "The enhancement package id is not a valid package name.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    const char *source_iso_path = game->is_showcase_package ? NULL : game->iso_path;
    if (source_iso_path && !memchr(game->iso_path, '\0', sizeof(game->iso_path))) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "Source disc image path is not NUL-terminated within its native field.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    if (source_iso_path && nk_platform_path_is_device(source_iso_path)) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "Source disc image path names a Windows device, not a file: %s",
            source_iso_path);
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    return nk_title_manifest_validate_aot_package(
        user_data_root, game->disc_id, game->enhancement_package_id, game->title_id,
        game->is_experimental,
        game->selected_executable, game->disc_version, source_iso_path,
        SR_CPUSTATE_ABI_VERSION, out_info,
        reason, reason_size);
}

typedef struct {
    NkEnhancementDeclarationIdentity primary;
    NkEnhancementDeclarationIdentity companion;
} LaunchDeclarationIdentities;

static bool launch_declaration_identity(
    const NkGameEntry *game, const NkLaunchEnhancementSources *sources,
    bool code_hook, const char *id, bool read_symbol_map, NkEnhancementDeclarationIdentity *out
) {
    char path[NK_MAX_PATH];
    return sources &&
           nk_title_manifest_enhancement_declaration_path(
               sources->user_root, sources->shipped_root, game->disc_id,
               code_hook, path, sizeof(path), NULL) &&
           nk_title_manifest_enhancement_declaration_identity(
               path, id, game->title_id, read_symbol_map, out);
}

static bool launch_declaration_identities(
    const NkGameEntry *game, const NkLaunchEnhancementSources *sources,
    bool read_symbol_map, LaunchDeclarationIdentities *out
) {
    memset(out, 0, sizeof(*out));
    const char *variant = game->enhancement_package_id;
    if (!nk_title_manifest_enhancement_variant_valid(variant)) return false;
    const char *plus = strchr(variant, '+');
    if (!plus) {
        return launch_declaration_identity(
            game, sources, game->enhancement_hook_only, variant, read_symbol_map, &out->primary);
    }
    char primary[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    size_t length = (size_t)(plus - variant);
    memcpy(primary, variant, length);
    primary[length] = '\0';
    return launch_declaration_identity(game, sources, false, primary, read_symbol_map, &out->primary) &&
           launch_declaration_identity(game, sources, true, plus + 1, read_symbol_map, &out->companion);
}

static const char *launch_declaration_problem(const NkGameEntry *game,
                                               const NkLaunchEnhancementSources *sources,
                                               const NkRuntimePackageInfo *checked) {
    const char *failure = NULL;
    LaunchDeclarationIdentities current;
    if (!checked->enhancement_declaration.fingerprint[0] ||
        (strchr(game->enhancement_package_id, '+') &&
         !checked->code_hook_declaration.fingerprint[0])) {
        failure = "The enhanced runtime package predates declaration identity checks. "
                  "Rebuild it from the library.";
    } else if (!launch_declaration_identities(
                   game, sources, !checked->enhancement_explicit_symbol_map, &current)) {
        failure = "The selected Ace declaration or symbol map is unavailable or invalid. "
                  "Check the inputs before rebuilding the enhanced package.";
    } else if (strcmp(checked->enhancement_declaration.fingerprint, current.primary.fingerprint) != 0 ||
               strcmp(checked->code_hook_declaration.fingerprint, current.companion.fingerprint) != 0) {
        failure = "The selected Ace declaration changed. Rebuild the enhanced package "
                  "from the library.";
    } else if (strcmp(checked->enhancement_declaration.symbol_map_sha256,
                      current.primary.symbol_map_sha256) != 0 ||
               strcmp(checked->code_hook_declaration.symbol_map_sha256,
                      current.companion.symbol_map_sha256) != 0) {
        failure = "The selected Ace symbol map changed. Rebuild the enhanced package "
                  "from the library.";
    }
    return failure;
}

const char *nk_launch_android_declaration_problem(const char *root, const NkGameEntry *game,
                                                   const NkRuntimePackageInfo *info) {
    if (!game->enhancement_package_id[0]) return NULL;
    NkLaunchEnhancementSources sources = {0};
    const char *shipped = getenv("NK_ANDROID_ENHANCEMENTS");
    if (strlen(root) >= sizeof(sources.user_root) ||
        (shipped && strlen(shipped) >= sizeof(sources.shipped_root)))
        return "The Ace declaration path is too long.";
    snprintf(sources.user_root, sizeof(sources.user_root), "%s", root);
    if (shipped) snprintf(sources.shipped_root, sizeof(sources.shipped_root), "%s", shipped);
    return launch_declaration_problem(game, &sources, info);
}

NkRuntimePackageStatus nk_launch_validate_runtime_package_for_launch(
    const char *user_data_root,
    const NkGameEntry *game,
    const NkLaunchEnhancementSources *sources,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
) {
    NkRuntimePackageInfo checked = {0};
    NkRuntimePackageStatus status = nk_launch_validate_runtime_package(
        user_data_root, game, &checked, reason, reason_size);
    if (status == NK_RUNTIME_PACKAGE_OK && game->enhancement_package_id[0]) {
        const char *failure = launch_declaration_problem(game, sources, &checked);
        if (failure) {
            launch_error(reason, reason_size, failure);
            memset(&checked, 0, sizeof(checked));
            status = NK_RUNTIME_PACKAGE_STALE;
        }
    }
    if (out_info) *out_info = checked;
    return status;
}

bool nk_launch_runtime_package_cache_identity(
    const char *user_data_root,
    const NkGameEntry *game,
    char out_identity[65]
) {
    if (!game) {
        if (out_identity) out_identity[0] = '\0';
        return false;
    }
    if (!memchr(game->enhancement_package_id, '\0', sizeof(game->enhancement_package_id))) {
        if (out_identity) out_identity[0] = '\0';
        return false;
    }
    const char *source_iso_path = game->is_showcase_package ? NULL : game->iso_path;
    /* The checks nk_launch_validate_runtime_package makes, before the path is read: a field
       with no terminator, or a path that names a Windows device, has no cache identity
       (#3337). The package-status worker then validates the package, which refuses either
       by name. */
    if (source_iso_path && (!memchr(game->iso_path, '\0', sizeof(game->iso_path)) ||
                            nk_platform_path_is_device(source_iso_path))) {
        if (out_identity) out_identity[0] = '\0';
        return false;
    }
    return nk_title_manifest_aot_package_cache_identity(
        user_data_root, game->disc_id, game->enhancement_package_id, game->title_id,
        game->is_experimental,
        game->selected_executable, game->disc_version, source_iso_path,
        SR_CPUSTATE_ABI_VERSION, out_identity);
}

bool nk_launch_runtime_package_cache_identity_for_launch(
    const char *user_data_root,
    const NkGameEntry *game,
    const NkLaunchEnhancementSources *sources,
    char out_identity[65]
) {
    bool valid = nk_launch_runtime_package_cache_identity(user_data_root, game, out_identity);
    if (!valid || !game->enhancement_package_id[0]) return valid;

    LaunchDeclarationIdentities current;
    if (!launch_declaration_identities(game, sources, true, &current)) {
        out_identity[0] = '\0';
        return false;
    }
    NkSha256 hash;
    nk_sha256_init(&hash);
    nk_sha256_update(&hash, (const uint8_t *)out_identity, 64);
    nk_sha256_update(&hash, (const uint8_t *)&current, sizeof(current));
    uint8_t digest[32];
    nk_sha256_finish(&hash, digest);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); i++) {
        out_identity[i * 2] = hex[digest[i] >> 4];
        out_identity[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_identity[64] = '\0';
    return true;
}

#if defined(NK_SAVES_TEST_SEAMS)
static int s_test_title_holds_lock = -1;

void nk_launch_test_set_title_holds_lock(int holds) {
    s_test_title_holds_lock = holds;
}

static void (*s_test_before_second_look)(void *ctx) = NULL;
static void *s_test_before_second_look_ctx = NULL;

void nk_launch_test_set_before_second_look(void (*fn)(void *ctx), void *ctx) {
    s_test_before_second_look = fn;
    s_test_before_second_look_ctx = ctx;
}
#endif

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static NkLaunchSpawnGuardFn s_test_spawn_guard = NULL;
static void *s_test_spawn_guard_ctx = NULL;

void nk_launch_test_set_spawn_guard(NkLaunchSpawnGuardFn fn, void *ctx) {
    s_test_spawn_guard = fn;
    s_test_spawn_guard_ctx = ctx;
}

bool nk_launch_test_spawn_allowed(const char *executable_path) {
    return !s_test_spawn_guard || s_test_spawn_guard(executable_path, s_test_spawn_guard_ctx);
}

static int s_test_spawn_error = 0;
static NkSpawnBlock s_test_spawn_block = NK_SPAWN_BLOCK_NONE;

void nk_launch_test_set_spawn_failure(int os_error, NkSpawnBlock block) {
    s_test_spawn_error = os_error;
    s_test_spawn_block = block;
}

int nk_launch_test_spawn_error(int access_denied) {
    return s_test_spawn_error ? s_test_spawn_error : access_denied;
}

NkSpawnBlock nk_launch_test_spawn_block(int os_error) {
    return os_error != 0 && os_error == s_test_spawn_error ? s_test_spawn_block
                                                           : NK_SPAWN_BLOCK_NONE;
}
#endif

/* nk_platform_title_holds_launch_lock (#2744); a saves test build can stand in for a platform
   whose game runs in a process of its own (nk_launch_test_set_title_holds_lock). */
static bool launch_title_holds_stick_lock(void) {
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_test_title_holds_lock >= 0) return s_test_title_holds_lock != 0;
#endif
    return nk_platform_title_holds_launch_lock();
}

NkResult nk_launch_prepare_session(
    NkLaunchSession *session,
    const NkGameEntry *game,
    const char *repo_or_install_root
) {
    return nk_launch_prepare_session_with_declarations(
        session, game, repo_or_install_root, NULL);
}

NkResult nk_launch_prepare_session_with_declarations(
    NkLaunchSession *session,
    const NkGameEntry *game,
    const char *repo_or_install_root,
    const NkLaunchEnhancementSources *sources
) {
    if (!session || !game) return NK_ERROR_GENERIC;
    memset(session, 0, sizeof(*session));
    if (sources && game->enhancement_package_id[0]) session->enhancement_sources = *sources;

    bool use_boot_executable = game->boot_executable[0] != '\0';
    const char *boot_executable = use_boot_executable
        ? game->boot_executable : game->selected_executable;
    size_t boot_source_capacity = use_boot_executable
        ? sizeof(game->boot_executable) : sizeof(game->selected_executable);
    if (!memchr(boot_executable, '\0', boot_source_capacity)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "boot_executable exceeds the supported 255-byte limit or is not NUL-terminated.");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    if (!memchr(game->selected_executable, '\0',
                sizeof(game->selected_executable))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "selected_executable is not NUL-terminated within its native field.");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    if (!memchr(game->iso_path, '\0', sizeof(game->iso_path))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "iso_path is not NUL-terminated within its native field.");
        return NK_ERROR_INVALID_ISO;
    }
    if (nk_platform_path_is_device(game->iso_path)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Game source ISO path names a Windows device, not a file: %.*s",
                 (int)(sizeof(session->last_error) - 64u), game->iso_path);
        return NK_ERROR_INVALID_ISO;
    }

    char default_root[NK_MAX_PATH];
    const char *root = launch_effective_root(repo_or_install_root, default_root,
                                             sizeof(default_root));
    /* #366: `root` is a directory by contract. A direct file path is not an
       escape hatch in the generic API: handing the launcher an exact legacy
       binary path does not make it a validated runtime for this title, and
       deriving the working directory from a file root only existed to
       support that path. Assets resolve relative to the root the caller
       named. */
    snprintf(session->working_directory, sizeof(session->working_directory), "%s", root);
    snprintf(session->package_root, sizeof(session->package_root), "%s", root);
    /* Fonts have one root whatever package root the caller named: the per-user data directory
       (the platform's, which honours --user-data-root). A runtime root or a showcase root does not
       move the font cache, so the importer, this launcher and the runtime all read <that>/fonts/v2. */
    if (!nk_platform_get_app_data_dir(session->user_data_root, sizeof(session->user_data_root)))
        session->user_data_root[0] = '\0';
    snprintf(session->title_id, sizeof(session->title_id), "%s", game->title_id);
    session->learn_from_play = game->learn_from_play;
    snprintf(session->disc_id, sizeof(session->disc_id), "%s", game->disc_id);
    snprintf(session->game_title, sizeof(session->game_title), "%s", game->title_name);
    if (!memchr(game->enhancement_package_id, '\0', sizeof(game->enhancement_package_id))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The enhancement package id is not a valid package name.");
        return NK_ERROR_UNSUPPORTED_TITLE;
    }
    snprintf(session->enhancement_package_id, sizeof(session->enhancement_package_id), "%s",
             game->enhancement_package_id);
    session->enhancement_hook_only = game->enhancement_package_id[0] && game->enhancement_hook_only;
    int boot_written = snprintf(session->boot_executable,
                                sizeof(session->boot_executable), "%s",
                                boot_executable);
    if (boot_written < 0 || (size_t)boot_written >= sizeof(session->boot_executable)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "boot_executable exceeds the supported 255-byte limit.");
        return NK_ERROR_INVALID_EXECUTABLE;
    }
    snprintf(session->selected_executable, sizeof(session->selected_executable), "%s",
             game->selected_executable);
    snprintf(session->prepared_root, sizeof(session->prepared_root), "%s", game->prepared_root);

    session->config.resolution_scale = 1;
    session->config.present_scaling = NK_PRESENT_SCALING_SHARP;
    session->config.present_upscale = NK_PRESENT_UPSCALE_OFF;
    session->config.movie_upscale = NK_MOVIE_UPSCALE_OFF;
    session->config.low_latency = false;
    session->config.hdr_nits = 0;
    session->config.fast_forward_speed = 3;
    session->config.fps_cap = -1;
    session->config.fullscreen = false;
    session->config.vsync = true;
    session->config.pause_in_background = false;
    session->config.benchmark_mode = false;
    session->config.gui_mode = false;
    session->config.master_volume = 100;
    snprintf(session->config.ace_spec, sizeof(session->config.ace_spec), "off");
    session->config.ace_report_path[0] = '\0';
    session->config.game_language = 1;
    snprintf(session->config.nickname, sizeof(session->config.nickname), "%s", NK_NICKNAME_DEFAULT);
    session->config.online_play_port_offset = NK_RELAY_PORT_OFFSET;
    session->config.adhoc_cross_play = true;

    NkRuntimePackageInfo package_info;
    char package_error[1024] = "";
    NkRuntimePackageStatus package_status = nk_launch_validate_runtime_package_for_launch(
        root, game, sources, &package_info, package_error, sizeof(package_error));
    bool package_valid = package_status == NK_RUNTIME_PACKAGE_OK;
    if (package_valid) {
        session->package_launch = true;
        session->experimental_package = game->is_experimental;
        session->showcase_package = game->is_showcase_package;
        snprintf(session->working_directory, sizeof(session->working_directory), "%s",
                 package_info.package_root);
        snprintf(session->executable_path, sizeof(session->executable_path), "%s",
                 package_info.executable_path);
        snprintf(session->image_path, sizeof(session->image_path), "%s",
                 package_info.image_path);
    } else if (game->enhancement_package_id[0]) {
        /* The user chose the enhanced build: it launches or the launch fails.
           Neither the authentic package nor a developer layout stands in. */
        snprintf(session->last_error, sizeof(session->last_error), "%s",
                 package_error[0] ? package_error : "The enhanced runtime package is not valid.");
        return package_status == NK_RUNTIME_PACKAGE_MISSING
            ? NK_ERROR_FILE_NOT_FOUND : NK_ERROR_UNSUPPORTED_TITLE;
    } else if (launch_package_directory_exists(root, game->disc_id)) {
        snprintf(session->last_error, sizeof(session->last_error), "%s",
                 package_error[0] ? package_error :
                 "Runtime package cache entry is incomplete; rebuild it from the library.");
        return package_status == NK_RUNTIME_PACKAGE_MISSING
            ? NK_ERROR_FILE_NOT_FOUND : NK_ERROR_UNSUPPORTED_TITLE;
    } else if (game->is_experimental) {
        snprintf(session->last_error, sizeof(session->last_error), "%s",
                 package_error[0] ? package_error : "Experimental runtime package is not valid.");
        return package_status == NK_RUNTIME_PACKAGE_MISSING
            ? NK_ERROR_FILE_NOT_FOUND : NK_ERROR_UNSUPPORTED_TITLE;
    }

    /* Catalog identities remain tied to the generated catalog. Experimental
       entries use their validated private profile's generic manifest. */
    char identity_error[512] = "";
    NkTitleEntrySnapshot title_snapshot = {0};
    if (game->is_experimental) {
        char profile_hash[65];
        bool selected = package_info.launch_manifest_path[0]
            ? nk_title_manifest_read_package_title(
                &package_info, game->disc_id, game->title_id, &title_snapshot,
                identity_error, sizeof(identity_error))
            : nk_title_manifest_read_experimental_profile(
                root, game->disc_id, game->title_id, game->selected_executable,
                &title_snapshot, profile_hash, identity_error,
                sizeof(identity_error));
        if (!selected) {
            nk_title_catalog_snapshot_release(&title_snapshot);
            snprintf(session->last_error, sizeof(session->last_error), "%s",
                     identity_error[0] ? identity_error : "Experimental profile is invalid.");
            return NK_ERROR_UNSUPPORTED_TITLE;
        }
    } else {
        if (!launch_select_entry(game, &title_snapshot, identity_error,
                                 sizeof(identity_error))) {
            nk_title_catalog_snapshot_release(&title_snapshot);
            snprintf(session->last_error, sizeof(session->last_error), "%s",
                     identity_error);
            return NK_ERROR_UNSUPPORTED_TITLE;
        }
    }
    const NkTitleEntry *entry = &title_snapshot.entry;
    const char *game_name = entry->game_name;

    /* Catalogued developer layouts remain available to direct launch API
       callers. The player UI requires the package validator before Play. */
    if (!package_valid && !find_candidate_executable(root, game_name, entry->id,
                                   session->executable_path,
                                   sizeof(session->executable_path))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Runtime binary not found for title %.64s under root: %.120s",
                 entry->id, root);
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_FILE_NOT_FOUND;
    }
    if (!package_valid && !find_candidate_image(session->working_directory,
                              session->executable_path, game_name, entry->id,
                              session->image_path,
                              sizeof(session->image_path))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Runtime image not found for title %.64s under root: %.120s",
                 entry->id, session->working_directory);
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_FILE_NOT_FOUND;
    }

    /* 3. Addresses from the same validated entry that supplied the identity.
       Catalog membership is the validation: an undescribed title already
       failed in launch_select_entry (this is where the old hard-coded
       0x0029a060 fallback fabricated a launch instead). A declared zero
       base/entry is the manifest's own launch value -- legacy retail titles
       launch at 0 0 as documented -- not an unknown-address guess, and the
       Python planner reads the same fields identically. */
    session->base_address = entry->executable_base;
    /* A title's runtime bindings name addresses inside one exact executable.
       Reuse the catalog's build identity (the same on-disc SHA-256 used by the
       card and package builder): a listed or untracked build uses its declared
       run entry, while an unlisted build starts at its own executable entry. */
    const char *build_disc_id = game->disc_id[0]
        ? game->disc_id : entry->primary_disc_id;
    /* identify_build fails only for a disc id that does not normalize; no build
       row can name such an id, so the title records no builds for it (untracked)
       and its run entry stands, as before builds were recorded. */
    bool unlisted_build = false;
    if (build_disc_id && build_disc_id[0]) {
        NkBuildIdentity build_identity;
        if (nk_title_manifest_identify_build(
                build_disc_id, game->iso_path,
                game->selected_executable[0] ? game->selected_executable : NULL,
                &build_identity)) {
            /* A build the manifest records as known-bad is refused here, with
               its recorded reason, as the card preflight and the Python
               staging (BUILD_KNOWN_BAD) refuse it: a direct launch, or one
               prepared after the disc changed since its card was checked,
               must not start it with bindings recorded for another build. */
            if (build_identity.status == NK_BUILD_KNOWN_BAD) {
                char build_text[512];
                nk_title_manifest_describe_build(&build_identity, build_text,
                                                 sizeof(build_text));
                snprintf(session->last_error, sizeof(session->last_error),
                         "BUILD_KNOWN_BAD: %s", build_text);
                session->base_address = 0u;
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_UNSUPPORTED_TITLE;
            }
            unlisted_build = build_identity.status == NK_BUILD_UNLISTED;
        }
    }
    session->entry_point = unlisted_build
        ? entry->executable_entry : entry->run_entry;

    /* A completed native staging transaction carries the source EBOOT under
     * prepared_root. Validate it before any launch environment is assembled;
     * this keeps a malformed or mismatched staged image from being mistaken
     * for a usable runtime input. PSP ~PSP containers are accepted only as a
     * bounded container boundary; their encrypted inner ELF is a later
     * decryption capability. */
    if (game->assets_staged) {
        if (!launch_find_staged_executable(game, session->staged_executable_path,
                                           sizeof(session->staged_executable_path))) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Staged title %s has no EBOOT.BIN under prepared_root",
                     session->disc_id);
            nk_title_catalog_snapshot_release(&title_snapshot);
            return NK_ERROR_FILE_NOT_FOUND;
        }
        char staged_error[256];
        NkLaunchExecutableInfo staged_info;
        NkResult staged_result = nk_launch_validate_staged_executable(
            game, entry, &staged_info, staged_error, sizeof(staged_error));
        if (staged_result != NK_OK) {
            snprintf(session->last_error, sizeof(session->last_error), "%s",
                     staged_error[0] ? staged_error : "Staged executable validation failed");
            nk_title_catalog_snapshot_release(&title_snapshot);
            return staged_result;
        }
        session->staged_executable_checked = true;
        session->staged_executable_info = staged_info;
    }

    /* 4. Resolve the manifest-owned data root. The same resolver powers the
       player's readiness checks, so an absent folder cannot look launchable. */
    char sep = nk_platform_path_separator();
    const char *asset_root = session->package_launch
        ? session->package_root : session->working_directory;
    NkLaunchDataRootStatus data_status = launch_resolve_data_root(
        game, entry, asset_root, session->dataroot_path,
        sizeof(session->dataroot_path));
    if (data_status != NK_LAUNCH_DATA_ROOT_READY &&
        data_status != NK_LAUNCH_DATA_ROOT_NOT_REQUIRED) {
        if (data_status == NK_LAUNCH_DATA_ROOT_MISSING) {
            launch_describe_missing_data_root(
                entry, session->last_error, sizeof(session->last_error));
        } else {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Title data root could not be resolved.");
        }
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_FILE_NOT_FOUND;
    }

    if (!launch_resolve_loose_content_roots(entry, session->dataroot_path,
                                            session->loose_content_roots,
                                            sizeof(session->loose_content_roots))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Loose-content root binding could not be resolved; "
                 "check the manifest's filesystem.loose_content_roots entries.");
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_FILE_NOT_FOUND;
    }

    /* 5. Resolve the project font directory: <asset_root>/font, else the app's bundled
       <files>/font (Android, #4012: the APK's project fonts are unpacked there, and a package
       launch's asset root, the per-user data folder, holds none), else for a bundled demo the
       fonts beside the player: its asset root is the demos folder. The user-imported cache is not
       named here: SR_USER_DATA_ROOT carries that root to the runtime, which reads the import through
       it. Naming the cache as SR_FONTDIR would make the runtime refuse the project source, so a
       partial import would drop the slots it does not cover. */
    {
        char bundled_root[NK_MAX_PATH];
        char font_root[NK_MAX_PATH];
        char cand_font[NK_MAX_PATH * 2];
        int fw = -1;
        if (!nk_platform_get_bundled_files_dir(bundled_root, sizeof(bundled_root)) &&
            !(session->showcase_package && launch_program_folder(bundled_root, sizeof(bundled_root)))) {
            bundled_root[0] = '\0';
        }
        if (nk_launch_project_font_root(asset_root, bundled_root, font_root, sizeof(font_root))) {
            fw = snprintf(cand_font, sizeof(cand_font), "%s%c%s", font_root, sep,
                          NK_FONT_PROJECT_SUBDIR);
        }
        if (fw > 0 && (size_t)fw < sizeof(cand_font)) {
            char absolute_font[NK_MAX_PATH];
            if (nk_platform_absolute_path(cand_font, absolute_font, sizeof(absolute_font))) {
                safe_copy_path(session->font_dir, sizeof(session->font_dir), absolute_font);
            } else {
                safe_copy_path(session->font_dir, sizeof(session->font_dir), cand_font);
            }
        }
    }

    /* 5b. Resolve a writable Memory Stick root.
     *
     * SR_MEMSTICK was hard-coded to the relative path "saves", which the
     * runtime resolves under its own working directory. A packaged install
     * below a read-only location -- Program Files, /usr/lib, a signed app
     * bundle -- therefore could not create save data at all, and every title
     * was routed into the same unintended root. Prefer the title catalog's own
     * memory_stick_root when that location is genuinely writable, which keeps
     * the documented per-title developer layout working from a repository
     * checkout. A package launch uses the per-user shared stick,
     * <saves>/Memory Stick (#2744), which nk_launch_start makes ready under the
     * stick lock: it is not created here. Any other launch without a root
     * uses the platform per-user save directory with a per-disc subdirectory,
     * which is writable by construction and keeps titles apart. */
    session->memstick_root[0] = 0;
    /* An explicit SR_MEMSTICK in the launcher's own environment wins, so a
     * wrapper such as tools/isolated_run.py can point a launched title at a
     * disposable copy; the value is exported to the child below unchanged. It
     * is read through the UTF-8 environment reader: on Windows the narrow
     * getenv gives code-page bytes, so a folder named outside the ANSI code
     * page was refused as unwritable. Every candidate below is stored absolute
     * by launch_store_writable_dir. */
    {
        char forced[NK_MAX_PATH * 2];
        int forced_state = nk_platform_env_utf8("SR_MEMSTICK", forced, sizeof(forced));
        if (forced_state < 0 || (forced_state > 0 && forced[0])) {
            if (forced_state > 0 && nk_platform_path_is_device(forced)) {
                /* Checked before any probe file is written through it. */
                snprintf(session->last_error, sizeof(session->last_error),
                         "SR_MEMSTICK names a Windows device, not a folder; refusing to "
                         "fall back to the default save location.");
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_IO;
            }
            /* A real card, a network share or a drive's top folder is refused before any
               folder or probe file is made there (#3739). */
            if (forced_state > 0 &&
                !launch_memstick_root_allowed(session, forced, NK_MEMSTICK_ROOT_EXPLICIT)) {
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_MEMSTICK_ROOT_REFUSED;
            }
            if (forced_state < 0 ||
                !launch_store_writable_dir(forced, session->memstick_root,
                                           sizeof(session->memstick_root))) {
                /* A redirect request must never fall back to the real Memory Stick. */
                snprintf(session->last_error, sizeof(session->last_error),
                         "SR_MEMSTICK is set but is not a writable directory; refusing to "
                         "fall back to the default save location.");
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_IO;
            }
        }
    }
    if (session->memstick_root[0] == 0 && !session->package_launch && game->assets_staged && game->prepared_root[0]) {
        char cand_ms[NK_MAX_PATH * 2];
        if (launch_join_path(game->prepared_root, "memstick",
                             cand_ms, sizeof(cand_ms))) {
            if (!launch_store_derived_memstick(session, cand_ms)) {
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_MEMSTICK_ROOT_REFUSED;
            }
        }
    }
    if (!session->package_launch && session->memstick_root[0] == 0 &&
        entry && entry->memory_stick_root && *entry->memory_stick_root) {
        char cand_ms[NK_MAX_PATH * 2];
        if (launch_join_path(session->working_directory, entry->memory_stick_root,
                             cand_ms, sizeof(cand_ms))) {
            if (!launch_store_derived_memstick(session, cand_ms)) {
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_MEMSTICK_ROOT_REFUSED;
            }
        }
    }
    if (session->memstick_root[0] == 0 && session->package_launch &&
        !launch_title_holds_stick_lock()) {
        /* One named note, with no path: the game keeps its own folder (nk_launch.h). */
        session->shared_stick_deferred = true;
        fprintf(stderr, "[nakagawa] SHARED_STICK_DEFERRED: on this platform the game runs in a "
                "process of its own that cannot hold the shared Memory Stick yet, so it keeps "
                "its own save folder\n");
    }
    if (session->memstick_root[0] == 0 && session->package_launch &&
        !session->shared_stick_deferred) {
        char saves[NK_MAX_PATH];
        NkMemstickPaths paths;
        /* The shared stick is a derived root like the others: checked (#3739) before the
           saves folder or anything in it is made. */
        if (nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) &&
            nk_memstick_layout_paths(saves, &paths) &&
            !launch_memstick_root_allowed(session, paths.stick, NK_MEMSTICK_ROOT_DERIVED)) {
            nk_title_catalog_snapshot_release(&title_snapshot);
            return NK_ERROR_MEMSTICK_ROOT_REFUSED;
        }
        if (nk_platform_get_path(NK_PATH_SAVES, saves, sizeof(saves)) &&
            nk_platform_mkdir_p(saves) &&
            nk_platform_real_path(saves, session->shared_stick_saves,
                                  sizeof(session->shared_stick_saves)) &&
            nk_memstick_layout_paths(session->shared_stick_saves, &paths) &&
            strlen(paths.stick) < sizeof(session->memstick_root)) {
            snprintf(session->memstick_root, sizeof(session->memstick_root), "%s", paths.stick);
        } else {
            session->shared_stick_saves[0] = '\0';
            /* Windows gives no real path of a folder that this account may not open, so a saves
               folder of somebody else stops the start here and not at the stick's lock (#5988). */
            if (nk_memstick_layout_resolve_paths(&paths) && nk_memstick_saves_denied(&paths)) {
                snprintf(session->last_error, sizeof(session->last_error),
                         "SAVES_FOLDER_NOT_WRITABLE");
                nk_title_catalog_snapshot_release(&title_snapshot);
                return NK_ERROR_IO;
            }
        }
    } else if (session->memstick_root[0] == 0) {
        char saves_root[NK_MAX_PATH];
        if (nk_platform_get_path(NK_PATH_SAVES, saves_root, sizeof(saves_root))) {
            const char *slot = session->disc_id[0] ? session->disc_id
                             : (session->title_id[0] ? session->title_id : "unidentified");
            char cand_ms[NK_MAX_PATH * 2];
            if (launch_join_path(saves_root, slot, cand_ms, sizeof(cand_ms))) {
                if (!launch_store_derived_memstick(session, cand_ms)) {
                    nk_title_catalog_snapshot_release(&title_snapshot);
                    return NK_ERROR_MEMSTICK_ROOT_REFUSED;
                }
            }
        }
    }
    if (session->memstick_root[0] == 0) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "No writable save location: neither the install directory nor the "
                 "per-user save directory could be created or written.");
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_IO;
    }

    /* 6. Resolve ISO path */
    if (nk_platform_file_exists(game->iso_path)) {
        snprintf(session->iso_path, sizeof(session->iso_path), "%s", game->iso_path);
        snprintf(session->disc_digest, sizeof(session->disc_digest), "%.64s%.40s%.8s",
                 game->disc_stamp, game->content_sha1, game->content_crc32);
    } else if (nk_disc_document(game->iso_path)) {
        const char *problem = nk_android_disc_error(game->iso_path);
        snprintf(session->last_error, sizeof(session->last_error), "%s",
                 problem ? problem : "The original disc image is missing. Put it back or add the disc again.");
        nk_title_catalog_snapshot_release(&title_snapshot);
        return NK_ERROR_FILE_NOT_FOUND;
    } else {
        /* Check fallback under prepared_root/disc/game.iso. The checked join
           refuses an empty prepared root (which would name the filesystem
           root's disc/game.iso), and a fallback that does not fit the session's
           ISO path is refused by name rather than checked whole and stored cut. */
        char fallback_iso[NK_MAX_PATH + 32];
        char fallback_relative[16];
        snprintf(fallback_relative, sizeof(fallback_relative), "disc%cgame.iso", sep);
        bool have_fallback = launch_join_path(game->prepared_root, fallback_relative,
                                              fallback_iso, sizeof(fallback_iso)) &&
                             nk_platform_file_exists(fallback_iso);
        if (have_fallback && strlen(fallback_iso) >= sizeof(session->iso_path)) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "The prepared copy's disc image path is too long for a launch "
                     "(%u bytes; the limit is %u).",
                     (unsigned)strlen(fallback_iso), (unsigned)(sizeof(session->iso_path) - 1u));
            nk_title_catalog_snapshot_release(&title_snapshot);
            return NK_ERROR_PATH_TOO_LONG;
        }
        if (have_fallback) {
            safe_copy_path(session->iso_path, sizeof(session->iso_path), fallback_iso);
        } else if (game->assets_staged && session->staged_executable_path[0]) {
            /* The promoted EBOOT and data root are enough for a staged launch
             * preparation. Leave PSP_ISO unset rather than relabelling the
             * executable as an ISO. */
            session->iso_path[0] = '\0';
        } else {
            snprintf(session->last_error, sizeof(session->last_error), "Game source ISO not found: %.*s", (int)(sizeof(session->last_error) - 30), game->iso_path);
            nk_title_catalog_snapshot_release(&title_snapshot);
            return NK_ERROR_FILE_NOT_FOUND;
        }
    }

    nk_title_catalog_snapshot_release(&title_snapshot);
    return NK_OK;
}

/* The build an online or Local play room compares (#4952): 16 hex digits of the SHA-256 of the package's build
   identity, the four values that say which Nakagawa built it, so PC and Android packages of one
   version agree. "unknown" for a game that is no package or whose package does not record them. */
static void launch_adhoc_build(const NkLaunchSession *session, char out[17]) {
    NkPackageBuildIdentity built;
    NkSha256 ctx;
    uint8_t digest[32];
    snprintf(out, 17u, "unknown");
    if (!session->package_launch ||
        !nk_title_manifest_aot_package_build_identity(session->package_root, session->disc_id,
                                                      session->enhancement_package_id, &built)) return;
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, (const uint8_t *)built.runtime_source_digest, 64u);
    nk_sha256_update(&ctx, (const uint8_t *)built.analyzer_sha256, 64u);
    nk_sha256_update(&ctx, (const uint8_t *)built.codegen_sha256, 64u);
    nk_sha256_update(&ctx, (const uint8_t *)built.planner_sha256, 64u);
    nk_sha256_finish(&ctx, digest);
    for (size_t i = 0u; i < 8u; i++) snprintf(out + 2u * i, 3u, "%02x", (unsigned)digest[i]);
}

/* The package owns its runtime. Separate a single complete Automatic token
   from the v1 line so runtimes that only know load=off/fast keep the other parts. */
static const char k_ace_auto_field[] = ";load=auto";

static const char *launch_ace_auto_field(const char *spec) {
    if (strncmp(spec, "v1;", 3) != 0) return NULL;
    const char *field = strstr(spec, ";load=");
    if (!field || strncmp(field, k_ace_auto_field, sizeof(k_ace_auto_field) - 1u) != 0)
        return NULL;
    const char *tail = field + sizeof(k_ace_auto_field) - 1u;
    if ((*tail && *tail != ';') || strstr(tail, ";load=")) return NULL;
    return field;
}

/* ---- The shared Memory Stick (#2744): its lock and its first move ---- */

static unsigned char launch_stick_fold(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool launch_stick_slot_same(const char *a, const char *b) {
    while (*a && launch_stick_fold((unsigned char)*a) == launch_stick_fold((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return launch_stick_fold((unsigned char)*a) == launch_stick_fold((unsigned char)*b);
}

static bool launch_stick_slot_portable(const char *slot) {
    if (!slot || !*slot || nk_memstick_layout_is_reserved_name(slot)) return false;
    for (; *slot; ++slot) {
        unsigned char c = launch_stick_fold((unsigned char)*slot);
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-' && c != '_')
            return false;
    }
    return true;
}

/* The old per-game folders the library and the catalog name, and the homebrew programs that
   own a PSP/GAME folder in them. The stock planner adds every stock-form folder
   on disk besides. */
typedef struct {
    NkMemstickPlanInput inputs[NK_MEMSTICK_LAYOUT_MAX_SOURCES - 1u];
    NkMemstickHomebrewOwner owners[2u * (NK_MAX_GAMES + 1u)];
    char owner_names[2u * (NK_MAX_GAMES + 1u)][NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
    size_t input_count;
    size_t owner_count;
    bool overflow;
} LaunchStickInventory;

static void launch_stick_add_game(LaunchStickInventory *inventory, const NkMemstickPaths *paths,
                                  const char *disc_id, const char *title_id, const char *iso) {
    const char *slots[] = {disc_id, title_id};
    const char *disc = launch_stick_slot_portable(disc_id) &&
                       !nk_disc_id_is_non_retail_key(disc_id) ? disc_id : NULL;
    char folder[NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
    bool homebrew = iso && *iso && nk_pbp_homebrew_find_view(iso, folder, sizeof(folder)) ==
                                   NK_PBP_HB_VIEW_FOUND;
    for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i) {
        const char *slot = slots[i];
        if (!launch_stick_slot_portable(slot)) continue;
        size_t j = 0u;
        while (j < inventory->input_count &&
               !launch_stick_slot_same(inventory->inputs[j].slot, slot)) ++j;
        if (j == sizeof(inventory->inputs) / sizeof(inventory->inputs[0])) {
            inventory->overflow = true;
            return;
        }
        if (j == inventory->input_count)
            inventory->inputs[inventory->input_count++] = (NkMemstickPlanInput){slot, disc};
        if (!homebrew) continue;
        char old[NK_MAX_PATH];
        if (inventory->owner_count == sizeof(inventory->owners) / sizeof(inventory->owners[0])) {
            inventory->overflow = true;
            return;
        }
        if (!launch_join_path(paths->saves, slot, old, sizeof(old))) continue;
        /* SAME_PROGRAM: also a program that changed its own EBOOT.PBP there. */
        NkPbpHomebrewStickOwner owned = nk_pbp_homebrew_stick_owner(iso, folder, old);
        if (owned != NK_PBP_HB_STICK_SEEDED && owned != NK_PBP_HB_STICK_SAME_PROGRAM) continue;
        size_t k = inventory->owner_count++;
        snprintf(inventory->owner_names[k], sizeof(inventory->owner_names[k]), "%s", folder);
        inventory->owners[k] = (NkMemstickHomebrewOwner){slot, inventory->owner_names[k]};
    }
}

static bool launch_stick_plan(const NkLaunchSession *session, const NkMemstickPaths *paths,
                              NkMemstickSavePlan *out) {
    NkLibrary *library = malloc(sizeof(*library));
    LaunchStickInventory *inventory = calloc(1u, sizeof(*inventory));
    bool ok = false;
    memset(out, 0, sizeof(*out));
    if (library && inventory) {
        nk_library_init(library);
        /* A game left out for its long path counts like a removed one: the stock planner finds
           its old folder by name. */
        if (nk_library_load(library, NULL) == NK_OK || library->left_out) {
            launch_stick_add_game(inventory, paths, session->disc_id, session->title_id,
                                  session->iso_path);
            for (int i = 0; i < library->count; ++i) {
                const NkGameEntry *game = nk_library_get(library, i);
                if (game) launch_stick_add_game(inventory, paths, game->disc_id, game->title_id,
                                                game->iso_path);
            }
            for (int i = 0; i < nk_title_catalog_count; ++i) {
                const NkTitleEntry *title = &nk_title_catalog_entries[i];
                launch_stick_add_game(inventory, paths, title->primary_disc_id, title->id, NULL);
            }
            ok = !inventory->overflow &&
                 nk_memstick_plan_stock_legacy(paths->saves, inventory->inputs,
                                               inventory->input_count, inventory->owners,
                                               inventory->owner_count, out);
        }
    }
    free(inventory);
    free(library);
    return ok;
}

/* The layout record names the player that wrote it: the caller's version, or "unknown" for a
   caller that names none, never a guess. */
static const char *launch_stick_written_by(const NkLaunchSession *session) {
    return session->stick_written_by[0] ? session->stick_written_by : "unknown";
}

/* Append `name` as one line of `list`; false when it does not fit. */
static bool launch_stick_list_add(char *list, size_t size, const char *name) {
    size_t used = strlen(list);
    int n = snprintf(list + used, size - used, "%s%s", used ? "\n" : "", name);
    if (n < 0 || (size_t)n >= size - used) {
        list[used] = '\0';
        return false;
    }
    return true;
}

static bool launch_stick_list_has(const char *list, const char *name) {
    size_t length = strlen(name);
    for (const char *line = list; *line;) {
        size_t span = strcspn(line, "\n");
        if (span == length && !strncmp(line, name, length)) return true;
        line += span;
        if (*line) ++line;
    }
    return false;
}

/* Whether the folder `slot` holds the same units in both plans. */
static bool launch_stick_slot_units_same(const NkMemstickSavePlan *a, const NkMemstickSavePlan *b,
                                         const char *slot) {
    size_t i = 0u, j = 0u;
    for (;;) {
        while (i < a->unit_count && strcmp(a->units[i].slot, slot) != 0) ++i;
        while (j < b->unit_count && strcmp(b->units[j].slot, slot) != 0) ++j;
        if (i == a->unit_count || j == b->unit_count)
            return i == a->unit_count && j == b->unit_count;
        const NkMemstickPlanUnit *x = &a->units[i++], *y = &b->units[j++];
        if (x->kind != y->kind || strcmp(x->parent, y->parent) || strcmp(x->name, y->name) ||
            memcmp(x->digest, y->digest, sizeof(x->digest)) != 0) return false;
    }
}

static const NkMemstickPlanSource *launch_stick_source(const NkMemstickSavePlan *plan,
                                                       const char *slot) {
    for (size_t i = 0; i < plan->source_count; ++i) {
        if (!strcmp(plan->sources[i].slot, slot)) return &plan->sources[i];
    }
    return NULL;
}

/* The folders that changed between two plans of the same saves folder, one per line. */
static void launch_stick_changed(const NkMemstickSavePlan *before, const NkMemstickSavePlan *after,
                                 bool unreadable, char *list, size_t size) {
    for (int pass = 0; pass < 2; ++pass) {
        const NkMemstickSavePlan *one = pass ? after : before, *other = pass ? before : after;
        for (size_t i = 0; i < one->source_count; ++i) {
            const NkMemstickPlanSource *source = &one->sources[i];
            const NkMemstickPlanSource *peer = launch_stick_source(other, source->slot);
            const NkMemstickPlanSource *current = pass ? source : peer;
            if (unreadable != (current && current->status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE))
                continue;
            bool changed = !peer || peer->status != source->status ||
                           !launch_stick_slot_units_same(one, other, source->slot);
            if (changed && !launch_stick_list_has(list, source->slot) &&
                !launch_stick_list_add(list, size, source->slot)) {
                /* Unreadable folders surface again on the next plan. A change may not,
                   so refuse without offering a partial choice in that case. */
                if (!unreadable) list[0] = '\0';
                return;
            }
        }
    }
}

/* Record the card's entire selection before planning, even if a listed folder is readable
   again. Each nonempty name takes at least two bytes including its newline or final NUL. */
static bool launch_stick_leave_out(NkLaunchSession *session, const NkMemstickPaths *paths) {
    char copy[sizeof(session->stick_leave_out)];
    const char *slots[sizeof(copy) / 2u];
    size_t count = 0u;
    snprintf(copy, sizeof(copy), "%s", session->stick_leave_out);
    session->stick_leave_out[0] = '\0';
    for (char *line = copy; *line;) {
        size_t span = strcspn(line, "\n");
        char *next = line + span + (line[span] ? 1u : 0u);
        line[span] = '\0';
        if (*line) slots[count++] = line;
        line = next;
    }
    const char *reason = session->stick_leave_out_unreadable ? "MIGRATION_SOURCE_UNREADABLE"
                                                             : "MIGRATION_SOURCE_CHANGING";
    return nk_memstick_leave_out_sources(paths->saves, slots, count, reason,
                                         launch_stick_written_by(session), session->last_error,
                                         sizeof(session->last_error)) == NK_MEMSTICK_LAYOUT_OK;
}

/* No frozen plan yet: plan the first move and freeze it. */
static NkMemstickSharedResult launch_stick_begin(NkLaunchSession *session,
                                                 const NkMemstickPaths *paths) {
    if (session->stick_leave_out[0] && !launch_stick_leave_out(session, paths))
        return NK_MEMSTICK_SHARED_REFUSED;

    char *err = session->last_error;
    const size_t err_size = sizeof(session->last_error);
    NkMemstickSavePlan plan;
    if (!launch_stick_plan(session, paths, &plan)) {
        snprintf(err, err_size, "SAVES_NOT_MOVED: MIGRATION_SOURCE_UNREADABLE");
        return NK_MEMSTICK_SHARED_REFUSED;
    }
    /* Offer only whole names. Any remaining unreadable folders get the next card. */
    char *folders = session->stick_move_folders;
    const size_t size = sizeof(session->stick_move_folders);
    for (size_t i = 0; i < plan.source_count; ++i) {
        if (plan.sources[i].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE &&
            !launch_stick_list_add(folders, size, plan.sources[i].slot)) break;
    }
    if (folders[0]) {
        nk_memstick_save_plan_free(&plan);
        snprintf(err, err_size, "SAVES_NOT_MOVED: MIGRATION_SOURCE_UNREADABLE");
        return NK_MEMSTICK_SHARED_REFUSED;
    }
    NkMemstickSharedResult result = nk_memstick_open_shared(
        paths->saves, &plan, launch_stick_written_by(session), err, err_size);
    if (result == NK_MEMSTICK_SHARED_REFUSED && strstr(err, "MIGRATION_SOURCE_CHANGING")) {
        NkMemstickSavePlan again;
        if (launch_stick_plan(session, paths, &again)) {
            launch_stick_changed(&plan, &again, false, folders, size);
            nk_memstick_save_plan_free(&again);
        }
    }
    nk_memstick_save_plan_free(&plan);
    return result;
}

static const char *launch_stick_copy_code(NkMemstickCollisionResult result) {
    switch (result) {
    case NK_MEMSTICK_COLLISION_SOURCE_CHANGING: return "MIGRATION_SOURCE_CHANGING";
    case NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE: return "MIGRATION_SOURCE_UNREADABLE";
    case NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT: return "MIGRATION_DESTINATION_CONFLICT";
    case NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED: return "MIGRATION_JOURNAL_DAMAGED";
    case NK_MEMSTICK_COLLISION_PATH_TOO_LONG: return "MIGRATION_PATH_TOO_LONG";
    default: return "MIGRATION_COPY_INCOMPLETE";
    }
}

/* Look at the old folders again after the copy's first check refused them. UNREADABLE: one can't be
   read. That says nothing about its saves, and a new plan would be refused for it too, so what is
   already copied stays. COPIED: they are as planned after all, and one was only held for a moment.
   CHANGING: the copy has to start again. */
static NkMemstickCollisionResult launch_stick_look_again(const NkMemstickPaths *paths) {
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_test_before_second_look) s_test_before_second_look(s_test_before_second_look_ctx);
#endif
    NkMemstickSavePlan frozen, now;
    if (nk_memstick_savedata_move_rescan(paths->saves, &frozen, &now) !=
        NK_MEMSTICK_COLLISION_COPIED) return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    NkMemstickCollisionResult result = frozen.source_count == now.source_count
        ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    for (size_t i = 0; i < now.source_count; ++i) {
        const NkMemstickPlanSource *source = &now.sources[i];
        if (source->status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE) {
            result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
            break;
        }
        const NkMemstickPlanSource *planned = launch_stick_source(&frozen, source->slot);
        if (!planned || planned->status != source->status ||
            !launch_stick_slot_units_same(&frozen, &now, source->slot))
            result = NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    }
    nk_memstick_save_plan_free(&now);
    nk_memstick_save_plan_free(&frozen);
    return result;
}

/* A refusal of the frozen plan's copy because old folders changed or cannot be read: it names
   them, for the card that offers to start without them. */
static NkMemstickSharedResult launch_stick_copy_refused(NkLaunchSession *session,
                                                        const NkMemstickPaths *paths,
                                                        const char *code) {
    NkMemstickSavePlan frozen, now;
    session->stick_move_folders[0] = '\0';
    if (nk_memstick_savedata_move_rescan(paths->saves, &frozen, &now) ==
        NK_MEMSTICK_COLLISION_COPIED) {
        launch_stick_changed(&frozen, &now, !strcmp(code, "MIGRATION_SOURCE_UNREADABLE"),
                             session->stick_move_folders,
                             sizeof(session->stick_move_folders));
        nk_memstick_save_plan_free(&now);
        nk_memstick_save_plan_free(&frozen);
    }
    snprintf(session->last_error, sizeof(session->last_error), "SAVES_NOT_MOVED: %s", code);
    return NK_MEMSTICK_SHARED_REFUSED;
}

/* Copy one group at a time, with the step callback before each group and once after the last.
   `run` remembers what it has verified, so a step reads only the save it copies (#3511). */
static NkMemstickSharedResult launch_stick_copy_groups(NkLaunchSession *session,
                                                       const NkMemstickPaths *paths,
                                                       NkMemstickMoveRun *run, bool *restart) {
    for (bool first = true;; first = false) {
        size_t done = 0u, total = 0u;
        nk_memstick_savedata_move_run_progress(run, &done, &total);
        if (session->stick_move_step &&
            !session->stick_move_step(session->stick_move_context, done, total)) {
            snprintf(session->last_error, sizeof(session->last_error), "SAVES_MOVE_CANCELLED");
            return NK_MEMSTICK_SHARED_REFUSED;
        }
        bool complete = false;
        NkMemstickCollisionResult result = nk_memstick_savedata_move_run_step(run, 1u, &complete);
        if (result == NK_MEMSTICK_COLLISION_SOURCE_CHANGING ||
            result == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE) {
            if (first && restart) {
                result = launch_stick_look_again(paths);
                if (result == NK_MEMSTICK_COLLISION_COPIED) continue;
                if (result == NK_MEMSTICK_COLLISION_SOURCE_CHANGING) {
                    *restart = true;
                    return NK_MEMSTICK_SHARED_REFUSED;
                }
            }
            return launch_stick_copy_refused(session, paths, launch_stick_copy_code(result));
        }
        if (result != NK_MEMSTICK_COLLISION_COPIED) {
            snprintf(session->last_error, sizeof(session->last_error), "SAVES_NOT_MOVED: %s",
                     launch_stick_copy_code(result));
            return NK_MEMSTICK_SHARED_REFUSED;
        }
        if (complete) {
            /* A Cancel pressed while the last group copied is honoured here, before the
               promotion: the copy stays logged as done and the next start promotes it. */
            nk_memstick_savedata_move_run_progress(run, &done, &total);
            if (session->stick_move_step &&
                !session->stick_move_step(session->stick_move_context, done, total)) {
                snprintf(session->last_error, sizeof(session->last_error),
                         "SAVES_MOVE_CANCELLED");
                return NK_MEMSTICK_SHARED_REFUSED;
            }
            return NK_MEMSTICK_SHARED_READY;
        }
    }
}

/* The frozen plan's copy, then the promotion. When `restart` is given and the first check of
   this copy finds the old folders no longer as the plan froze them, it asks for one restart
   instead of refusing. */
static NkMemstickSharedResult launch_stick_copy(NkLaunchSession *session,
                                                const NkMemstickPaths *paths, bool *restart) {
    NkMemstickMoveRun *run = NULL;
    NkMemstickCollisionResult opened = nk_memstick_savedata_move_run_open(paths->saves, &run);
    if (opened != NK_MEMSTICK_COLLISION_COPIED) {
        snprintf(session->last_error, sizeof(session->last_error), "SAVES_NOT_MOVED: %s",
                 launch_stick_copy_code(opened));
        return NK_MEMSTICK_SHARED_REFUSED;
    }
    NkMemstickSharedResult copied = launch_stick_copy_groups(session, paths, run, restart);
    nk_memstick_savedata_move_run_close(run);
    if (copied != NK_MEMSTICK_SHARED_READY) return copied;
    NkMemstickSharedResult promoted = nk_memstick_prepare_shared(
        paths->saves, NULL, launch_stick_written_by(session), session->last_error,
        sizeof(session->last_error));
    /* The promotion checks the old folders once more. */
    if (promoted == NK_MEMSTICK_SHARED_REFUSED) {
        if (strstr(session->last_error, "MIGRATION_SOURCE_CHANGING"))
            return launch_stick_copy_refused(session, paths, "MIGRATION_SOURCE_CHANGING");
        if (strstr(session->last_error, "MIGRATION_SOURCE_UNREADABLE"))
            return launch_stick_copy_refused(session, paths, "MIGRATION_SOURCE_UNREADABLE");
    }
    return promoted;
}

/* Set the unfinished first move aside so the next plan starts from the old folders as they are
   now (nk_memstick_savedata_move_set_aside). NEEDS_PLAN on success. */
static NkMemstickSharedResult launch_stick_set_aside(NkLaunchSession *session,
                                                     const NkMemstickPaths *paths) {
    if (nk_memstick_savedata_move_set_aside(paths->saves, NULL, 0u, session->last_error,
                                            sizeof(session->last_error)) != NK_MEMSTICK_LAYOUT_OK)
        return NK_MEMSTICK_SHARED_REFUSED;
    session->stick_move_restarted = true;
    session->last_error[0] = '\0';
    /* One named note, with no path. */
    fprintf(stderr, "[nakagawa] MIGRATION_RESTARTED: the old save folders no longer match the "
            "unfinished first move, so it was set aside and the move planned again from them\n");
    return NK_MEMSTICK_SHARED_NEEDS_PLAN;
}

/* What this start's first move kept beside the stick, for the player's notice. */
static void launch_stick_report_kept(NkLaunchSession *session, const NkMemstickPaths *paths) {
    NkMemstickKeptCopy *kept = NULL;
    size_t count = 0u;
    if (nk_memstick_first_move_kept(paths->saves, &kept, &count) != NK_MEMSTICK_COLLISION_COPIED)
        return;
    session->stick_kept_count = count;
    size_t used = 0u;
    for (size_t i = 0; i < count; ++i) {
        size_t room = sizeof(session->stick_kept) - used;
        int n = snprintf(session->stick_kept + used, room, "%s%s\t%s\t%s\t%s", used ? "\n" : "",
                         kept[i].path, kept[i].stick_slot, kept[i].kept_slot, kept[i].store_slot);
        if (n < 0 || (size_t)n >= room) {
            session->stick_kept[used] = '\0';
            break;
        }
        used += (size_t)n;
    }
    free(kept);
}

/* A separate hint lets a contender name the holder without touching the locked file. A damaged
   or missing hint never changes the lock. */
static void launch_stick_write_owner(const char *file, const char *title) {
    if (!nk_platform_path_missing(file)) (void)nk_remove_utf8(file);
    if (!nk_platform_path_missing(file)) return;
    FILE *out = nk_platform_fopen_private(file, "wb");
    if (!out) return;
    for (size_t i = 0; title[i] && i < NK_MAX_TITLE_LEN; ++i) {
        unsigned char c = (unsigned char)title[i];
        if (c >= 0x20u && c != 0x7fu) (void)fputc(c, out);
    }
    (void)fclose(out);
}

/* The holder's title, printable and with no path: a hint that names a folder is not shown. */
static void launch_stick_read_owner(const char *file, char *title, size_t size) {
    title[0] = '\0';
    FILE *in = nk_platform_open_regular_file(file);
    if (!in) return;
    size_t n = fread(title, 1u, size - 1u, in);
    (void)fclose(in);
    title[n] = '\0';
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)title[i];
        if (c < 0x20u || c == 0x7fu) title[i] = ' ';
    }
    if (strchr(title, '/') || strchr(title, '\\')) title[0] = '\0';
}

/* A refusal says its named codes ("SAVES_NOT_MOVED: MIGRATION_SOURCE_CHANGING") and nothing
   after them: the layout's own messages name files in <saves>, and a saves path is never shown
   on a card or written to the player's output. */
static void launch_stick_keep_codes(char *text) {
    size_t keep = 0u;
    for (size_t at = 0u;;) {
        size_t end = at;
        if (text[end] < 'A' || text[end] > 'Z') break;
        while ((text[end] >= 'A' && text[end] <= 'Z') || (text[end] >= '0' && text[end] <= '9') ||
               text[end] == '_') ++end;
        if (text[end] != '\0' && text[end] != ':') break;
        keep = end;
        if (text[end] != ':' || text[end + 1u] != ' ') break;
        at = end + 2u;
    }
    if (!keep) snprintf(text, 32u, "SAVES_NOT_MOVED");
    else text[keep] = '\0';
}

/* The write test of every other save folder (ensure_writable_dir) for the READY stick, whose
   folders are never made here: the stick itself and, once a game has saved, its PSP/SAVEDATA.
   The caller holds the stick lock, so no game sees the test's file. */
static bool launch_stick_writable(const NkMemstickPaths *paths) {
    char savedata[NK_MAX_PATH + 16];
    const char sep = nk_platform_path_separator();
    snprintf(savedata, sizeof(savedata), "%s%cPSP%cSAVEDATA", paths->stick, sep, sep);
    return dir_takes_a_file(paths->stick) &&
           (!nk_platform_dir_exists(savedata) || dir_takes_a_file(savedata));
}

/* The record can't be read, or the lock file not opened: the saves folder is where to look when
   that is because it belongs to somebody else (#5988). */
static void launch_stick_refuse_io(NkLaunchSession *session, const NkMemstickPaths *paths) {
    snprintf(session->last_error, sizeof(session->last_error), "%s",
             nk_memstick_saves_denied(paths) ? "SAVES_FOLDER_NOT_WRITABLE" : "SAVES_LAYOUT_IO");
}

/* Take the stick lock with no wait, then make the shared stick READY: open or resume the first
   move, plan it when it has not begun, copy it in bounded steps and promote it. */
static bool launch_stick_acquire(NkLaunchSession *session, const NkMemstickPaths *paths) {
    session->stick_move_folders[0] = '\0';
    session->stick_move_restarted = false;
    session->stick_kept[0] = '\0';
    session->stick_kept_count = 0u;
    /* Refuse an unreadable or newer record before making any launch metadata. */
    NkMemstickLayout existing;
    NkMemstickLayoutResult read = nk_memstick_layout_read(paths->saves, &existing,
                                      session->last_error, sizeof(session->last_error));
    const bool first_move = read == NK_MEMSTICK_LAYOUT_ABSENT ||
                            (read == NK_MEMSTICK_LAYOUT_OK &&
                             existing.state == NK_MEMSTICK_STATE_MOVING);
    nk_memstick_layout_free(&existing);
    if (read != NK_MEMSTICK_LAYOUT_ABSENT && read != NK_MEMSTICK_LAYOUT_OK) {
        if (read == NK_MEMSTICK_LAYOUT_IO) launch_stick_refuse_io(session, paths);
        else launch_stick_keep_codes(session->last_error);
        return false;
    }
    session->last_error[0] = '\0';
    if (!nk_platform_file_lock_acquire(&session->shared_stick_lock, paths->lock, 0u)) {
        /* Only another holder is "in use": a lock file that cannot be opened is the saves
           folder's own failure. */
        if (session->shared_stick_lock.failure != NK_FILE_LOCK_HELD) {
            launch_stick_refuse_io(session, paths);
            return false;
        }
        char title[NK_MAX_TITLE_LEN];
        launch_stick_read_owner(paths->owner, title, sizeof(title));
        snprintf(session->last_error, sizeof(session->last_error), "STICK_IN_USE%s%s",
                 title[0] ? ": " : "", title);
        return false;
    }
    /* A set-aside that a stop left part way is finished first, with the same named note as any
       set-aside, and counts as this start's one restart. */
    NkMemstickSharedResult ready =
        nk_memstick_savedata_move_set_aside_pending(paths->saves)
            ? launch_stick_set_aside(session, paths)
            : nk_memstick_open_shared(paths->saves, NULL, NULL, session->last_error,
                                      sizeof(session->last_error));
    /* "Start without these saves" after a refusal during the copy. */
    if (ready == NK_MEMSTICK_SHARED_MOVING && session->stick_leave_out[0])
        ready = launch_stick_set_aside(session, paths);
    if (ready == NK_MEMSTICK_SHARED_NEEDS_PLAN) ready = launch_stick_begin(session, paths);
    if (ready == NK_MEMSTICK_SHARED_MOVING) {
        /* One restart a start at most: an attempt whose frozen plan no longer matches the old
           folders is set aside and planned again from them, which loses nothing, since the old
           folders stay the saves until the promotion. */
        bool restart = false;
        ready = launch_stick_copy(session, paths,
                                  session->stick_move_restarted ? NULL : &restart);
        if (restart) {
            ready = launch_stick_set_aside(session, paths);
            if (ready == NK_MEMSTICK_SHARED_NEEDS_PLAN) ready = launch_stick_begin(session, paths);
            if (ready == NK_MEMSTICK_SHARED_MOVING) ready = launch_stick_copy(session, paths, NULL);
        }
    }
    if (ready != NK_MEMSTICK_SHARED_READY) {
        launch_stick_keep_codes(session->last_error);
        return false;
    }
    /* A stick that takes no file (restored from a backup as somebody else's, for example) is
       refused here: the game would run and lose its saves. */
    if (!launch_stick_writable(paths)) {
        snprintf(session->last_error, sizeof(session->last_error), "SAVES_STICK_NOT_WRITABLE");
        return false;
    }
    if (first_move) launch_stick_report_kept(session, paths);
    session->last_error[0] = '\0';
    launch_stick_write_owner(paths->owner,
                             session->game_title[0] ? session->game_title : session->disc_id);
    return true;
}

/* Give the stick back. Its holder clears the owner hint first, so no later contender names a
   game that has ended. */
static void launch_stick_give_back(NkLaunchSession *session) {
    NkMemstickPaths paths;
    if (session->shared_stick_lock.held && session->shared_stick_saves[0] &&
        nk_memstick_layout_paths(session->shared_stick_saves, &paths) &&
        !nk_platform_path_missing(paths.owner))
        (void)nk_remove_utf8(paths.owner);
    nk_platform_file_lock_drop(&session->play_lock);
    nk_platform_file_lock_drop(&session->shared_stick_lock);
}

/* The same executable can run all three modes. */
static bool launch_is_authentic(const NkLaunchSession *session) {
    return !session->config.timing_enabled &&
           (!session->config.ace_spec[0] || strcmp(session->config.ace_spec, "off") == 0);
}

/* ---- A game's output, bounded (#3750) ----------------------------------------------------
 *
 * The relay thread reads the game's output pipe, hands each line that holds "BOOT_EVENT" to
 * the reader's queue, and writes every byte to the run file. Up to NK_LAUNCH_RUN_LOG_MAX_BYTES
 * the file is the output as written. A write that would pass that size cuts the file first:
 * the head (the run's first part) stays where it is, the marker line and the BOOT_EVENT lines
 * of the part left out follow it, and the most recent part is moved up behind them, all in
 * place, before the file is cut to its new length. Each cut leaves at least
 * NK_LAUNCH_RUN_LOG_MAX_BYTES - NK_LAUNCH_RUN_LOG_HEAD_BYTES - NK_LAUNCH_RUN_LOG_TAIL_BYTES -
 * the marker's room free, so a long run is cut once in every few MiB it writes and never
 * rewrites more than the kept tail. */

#define LAUNCH_RELAY_CHUNK_BYTES NK_LAUNCH_OUTPUT_READ_BYTES
/* How far past the cut the first line start is looked for. */
#define LAUNCH_RELAY_LINE_SEARCH_BYTES NK_LAUNCH_RUN_LOG_LINE_SEARCH_BYTES
/* The pipe is polled this often, so a stop request is seen. */
#define LAUNCH_RELAY_POLL_MS 50u
/* The marker line, the BOOT_EVENT lines and the problem marks after it, and their newlines. */
#define LAUNCH_RELAY_MARKER_MAX 512u
#define LAUNCH_RELAY_GAP_MAX \
    (LAUNCH_RELAY_MARKER_MAX + 2u * NK_LAUNCH_RUN_LOG_GAP_EVENTS * (NK_LAUNCH_OUTPUT_LINE_MAX + 1u))

/* What the bound needs: a cut leaves the head, the gap, a tail that may run to the next line
   start, and the next write, all within the limit, with room to spare. */
typedef char launch_relay_bound_fits[
    (NK_LAUNCH_RUN_LOG_HEAD_BYTES + LAUNCH_RELAY_GAP_MAX + NK_LAUNCH_RUN_LOG_TAIL_BYTES +
     LAUNCH_RELAY_LINE_SEARCH_BYTES + LAUNCH_RELAY_CHUNK_BYTES <
     NK_LAUNCH_RUN_LOG_MAX_BYTES) ? 1 : -1];

static const char k_launch_event_prefix[] = "BOOT_EVENT ";
/* A problem mark of the pause menu (pause_mark_write in src/rt/gui.c, #3404). */
#define LAUNCH_RUN_LOG_MARK_PREFIX "SR_MARK: "

typedef struct {
    size_t length;
    char text[NK_LAUNCH_OUTPUT_LINE_MAX + 1u];
} LaunchEventLine;

typedef struct {
    LaunchEventLine lines[NK_LAUNCH_RUN_LOG_GAP_EVENTS];
    unsigned first;
    unsigned count;
} LaunchEventRing;

typedef struct NkOutputRelay NkOutputRelay;

struct NkOutputRelay {
    NkOutputPipe *pipe;
    NkThread *thread;
    NkMutex *mutex;
    FILE *file;

    /* The file. Before the first cut it is stream bytes [0, stream); after one, stream bytes
       [0, head_end), the gap (marker and kept event lines), then stream bytes
       [tail_stream, stream) from file offset tail_file. */
    uint64_t stream;
    uint64_t file_size;
    bool cut;
    uint64_t head_line_end;   /* stream offset just after the last newline below the head size */
    uint64_t head_end;
    uint64_t tail_stream;
    uint64_t tail_file;
    bool tail_at_line_start;
    uint64_t events_dropped;   /* the BOOT_EVENT lines in left-out bytes, every cut together */
    uint64_t events_left_out;  /* of those, the ones not kept after the marker */
    LaunchEventRing gap;       /* the last of them, which follow the marker */
    LaunchEventRing marks;     /* the last problem marks in left-out bytes, which follow those */
    LaunchEventLine left_out_line;  /* launch_relay_drop_events' line */
    int write_error;
    int read_error;
    bool reached_end;

    /* The line being read, '\r' left out as the player's reader leaves it out. */
    char line[NK_LAUNCH_OUTPUT_LINE_MAX + 1u];
    size_t line_length;
    bool line_too_long;

    /* The reader's queue, under mutex: records of a two-byte length and the line. */
    unsigned char queue[NK_LAUNCH_OUTPUT_QUEUE_BYTES];
    size_t queue_start;
    size_t queue_used;
    bool reader_attached;
    bool stop;
    bool done;
    bool discard;
    uint64_t dropped_lines;

    unsigned char read_buffer[LAUNCH_RELAY_CHUNK_BYTES];
    unsigned char copy_buffer[LAUNCH_RELAY_CHUNK_BYTES];
#if defined(NK_RELAY_TEST_SEAMS)
    NkMutex *test_feed;
    char test_path[NK_MAX_PATH];
    NkOutputRelay *test_next;
#endif
};

#if defined(NK_RELAY_TEST_SEAMS)
static NkOutputRelay *s_test_live_relays;
#endif

static void launch_ring_push(LaunchEventRing *ring, const char *text, size_t length) {
    unsigned slot;
    if (ring->count < NK_LAUNCH_RUN_LOG_GAP_EVENTS) {
        slot = (ring->first + ring->count) % NK_LAUNCH_RUN_LOG_GAP_EVENTS;
        ring->count++;
    } else {
        slot = ring->first;
        ring->first = (ring->first + 1u) % NK_LAUNCH_RUN_LOG_GAP_EVENTS;
    }
    LaunchEventLine *line = &ring->lines[slot];
    line->length = length;
    memcpy(line->text, text, length);
    line->text[length] = '\0';
}

static const LaunchEventLine *launch_ring_at(const LaunchEventRing *ring, unsigned index) {
    return &ring->lines[(ring->first + index) % NK_LAUNCH_RUN_LOG_GAP_EVENTS];
}

#if defined(NK_RELAY_TEST_SEAMS)
NkLaunchTestFileFault *nk_launch_test_file_fault;

static bool launch_test_fail(unsigned operation) {
    NkLaunchTestFileFault *fault = nk_launch_test_file_fault;
    if (!fault) return false;
    if (operation == NK_RUN_OPEN) fault->opens++;
    if (fault->calls >= fault->nth) fault->after_failure++;
    if (operation != (unsigned)fault->operation || ++fault->calls != fault->nth) return false;
    errno = fault->error;
    return true;
}

#define nk_platform_run_file_open(path) \
    (launch_test_fail(NK_RUN_OPEN) ? NULL : nk_platform_run_file_open(path))
#else
#define launch_test_fail(operation) false
#endif

static void launch_relay_write_failed(NkOutputRelay *relay) {
    if (relay->write_error == 0) relay->write_error = errno != 0 ? errno : EIO;
}

static bool launch_relay_write_at(NkOutputRelay *relay, uint64_t at, const void *data,
                                  size_t length) {
    if (relay->write_error != 0) return false;
    if (length == 0u) return true;
    errno = 0;
    if (launch_test_fail(NK_RUN_SEEK) || nk_fseek64(relay->file, (int64_t)at, SEEK_SET) != 0 ||
        launch_test_fail(NK_RUN_WRITE) || fwrite(data, 1u, length, relay->file) != length) {
        launch_relay_write_failed(relay);
        return false;
    }
    return true;
}

static bool launch_relay_read_at(NkOutputRelay *relay, uint64_t at, void *data, size_t length) {
    errno = 0;
    if (launch_test_fail(NK_RUN_SEEK) || nk_fseek64(relay->file, (int64_t)at, SEEK_SET) != 0 ||
        fread(data, 1u, length, relay->file) != length) {
        launch_relay_write_failed(relay);
        return false;
    }
    return true;
}

/* The file offset of a stream offset in the kept tail (or anywhere before the first cut). */
static uint64_t launch_relay_file_offset(const NkOutputRelay *relay, uint64_t stream_offset) {
    return relay->cut ? relay->tail_file + (stream_offset - relay->tail_stream) : stream_offset;
}

/* The BOOT_EVENT lines in file bytes [from, to), which a cut leaves out: each is counted, and the
   last ones stay in the gap. `at_line_start` says whether `from` starts a line. A line `to` cuts
   through (no line start in the tail's search) is counted and not kept, as one too long is. */
static bool launch_relay_drop_events(NkOutputRelay *relay, uint64_t from, uint64_t to,
                                     bool at_line_start) {
    LaunchEventLine *line = &relay->left_out_line;
    const size_t prefix = sizeof(k_launch_event_prefix) - 1u;
    bool skip = !at_line_start, too_long = false;
    line->length = 0u;
    while (from < to) {
        size_t piece = to - from > sizeof(relay->copy_buffer)
            ? sizeof(relay->copy_buffer) : (size_t)(to - from);
        if (!launch_relay_read_at(relay, from, relay->copy_buffer, piece)) return false;
        for (size_t i = 0u; i < piece; i++) {
            unsigned char ch = relay->copy_buffer[i];
            if (ch != '\n') {
                if (ch != 0u && line->length < NK_LAUNCH_OUTPUT_LINE_MAX)
                    line->text[line->length++] = (char)ch;
                else
                    too_long = true;
                continue;
            }
            if (line->length > 0u && line->text[line->length - 1u] == '\r') line->length--;
            if (!skip && line->length >= prefix &&
                memcmp(line->text, k_launch_event_prefix, prefix) == 0) {
                relay->events_dropped++;
                if (!too_long) launch_ring_push(&relay->gap, line->text, line->length);
            } else if (!skip && !too_long && line->length >= sizeof(LAUNCH_RUN_LOG_MARK_PREFIX) - 1u &&
                       memcmp(line->text, LAUNCH_RUN_LOG_MARK_PREFIX,
                              sizeof(LAUNCH_RUN_LOG_MARK_PREFIX) - 1u) == 0) {
                launch_ring_push(&relay->marks, line->text, line->length);
            }
            line->length = 0u;
            skip = too_long = false;
        }
        from += piece;
    }
    if (!skip && line->length >= prefix && memcmp(line->text, k_launch_event_prefix, prefix) == 0)
        relay->events_dropped++;
    return true;
}

/* Cut the file so that the next write fits (see the section comment). What that write brings is
   not in the file yet, so no number of the cut counts it. */
static bool launch_relay_cut(NkOutputRelay *relay) {
    if (!relay->cut) {
        relay->head_end = relay->head_line_end > 0u
            ? relay->head_line_end
            : (relay->stream < NK_LAUNCH_RUN_LOG_HEAD_BYTES ? relay->stream
                                                             : NK_LAUNCH_RUN_LOG_HEAD_BYTES);
    }
    /* The new tail: the last NK_LAUNCH_RUN_LOG_TAIL_BYTES, from the first line start in their
       first LAUNCH_RELAY_LINE_SEARCH_BYTES (nk_launch.h says what that keeps). */
    uint64_t lower = relay->cut ? relay->tail_stream : relay->head_end;
    uint64_t tail_stream = relay->stream > NK_LAUNCH_RUN_LOG_TAIL_BYTES
        ? relay->stream - NK_LAUNCH_RUN_LOG_TAIL_BYTES : 0u;
    if (tail_stream < lower) tail_stream = lower;
    bool tail_at_line_start = false;
    {
        uint64_t from = launch_relay_file_offset(relay, tail_stream);
        uint64_t end = launch_relay_file_offset(relay, relay->stream);
        size_t piece = end - from > LAUNCH_RELAY_LINE_SEARCH_BYTES
            ? LAUNCH_RELAY_LINE_SEARCH_BYTES : (size_t)(end - from);
        /* The byte before the candidate says whether it already starts a line. */
        if (from > 0u && tail_stream > lower) {
            unsigned char before;
            if (!launch_relay_read_at(relay, from - 1u, &before, 1u)) return false;
            if (before == '\n') tail_at_line_start = true;
        }
        if (!tail_at_line_start && piece > 0u) {
            if (!launch_relay_read_at(relay, from, relay->copy_buffer, piece)) return false;
            const unsigned char *newline =
                (const unsigned char *)memchr(relay->copy_buffer, '\n', piece);
            if (newline) {
                tail_stream += (uint64_t)(newline - relay->copy_buffer) + 1u;
                tail_at_line_start = true;
            }
        }
    }
    uint64_t tail_from = launch_relay_file_offset(relay, tail_stream);
    uint64_t file_end = launch_relay_file_offset(relay, relay->stream);
    bool head_ends_line = relay->head_end == 0u || relay->head_end == relay->head_line_end;

    /* The gap: the lines kept before, then the ones this cut leaves out, read from the file, so
       that the events in the tail, however many, take no place from them. */
    if (tail_stream > lower &&
        !launch_relay_drop_events(relay, launch_relay_file_offset(relay, lower), tail_from,
                                  relay->cut ? relay->tail_at_line_start : head_ends_line))
        return false;
    relay->events_left_out = relay->events_dropped - relay->gap.count;

    uint64_t left_out = tail_stream - relay->head_end;
    char marker[LAUNCH_RELAY_MARKER_MAX];
    int written = snprintf(
        marker, sizeof(marker),
        "%s[nakagawa] OUTPUT_CUT: %llu bytes of this run's output were left out here to keep "
        "this file within %u MiB: above are its first %llu bytes, below its latest ones (it "
        "had written %llu bytes when this line was written). The %u BOOT_EVENT lines of the "
        "left-out part that follow were kept; %llu more were left out.\n",
        head_ends_line ? "" : "\n", (unsigned long long)left_out,
        (unsigned)(NK_LAUNCH_RUN_LOG_MAX_BYTES / (1024u * 1024u)),
        (unsigned long long)relay->head_end, (unsigned long long)relay->stream,
        relay->gap.count, (unsigned long long)relay->events_left_out);
    if (written <= 0 || (size_t)written >= sizeof(marker)) {
        errno = EOVERFLOW;
        launch_relay_write_failed(relay);
        return false;
    }

    /* Write the gap over the bytes being left out, then move the tail up behind it. Every
       destination lies before its source, which the copy has already read. */
    uint64_t at = relay->head_end;
    if (!launch_relay_write_at(relay, at, marker, (size_t)written)) return false;
    at += (uint64_t)written;
    for (unsigned i = 0u; i < relay->gap.count + relay->marks.count; i++) {
        const LaunchEventLine *line = i < relay->gap.count
            ? launch_ring_at(&relay->gap, i) : launch_ring_at(&relay->marks, i - relay->gap.count);
        if (!launch_relay_write_at(relay, at, line->text, line->length) ||
            !launch_relay_write_at(relay, at + line->length, "\n", 1u)) return false;
        at += line->length + 1u;
    }
    uint64_t new_tail_file = at;
    if (new_tail_file > tail_from) {
        errno = EOVERFLOW;
        launch_relay_write_failed(relay);
        return false;
    }
    for (uint64_t from = tail_from; from < file_end;) {
        size_t piece = file_end - from > sizeof(relay->copy_buffer)
            ? sizeof(relay->copy_buffer) : (size_t)(file_end - from);
        if (!launch_relay_read_at(relay, from, relay->copy_buffer, piece) ||
            !launch_relay_write_at(relay, at, relay->copy_buffer, piece)) return false;
        from += piece;
        at += piece;
    }
    errno = 0;
    if (launch_test_fail(NK_RUN_TRUNCATE) || !nk_platform_file_truncate(relay->file, at)) {
        launch_relay_write_failed(relay);
        return false;
    }
    relay->cut = true;
    if (tail_stream > lower) relay->tail_at_line_start = tail_at_line_start;
    relay->tail_stream = tail_stream;
    relay->tail_file = new_tail_file;
    relay->file_size = at;
    return true;
}

static void launch_relay_write(NkOutputRelay *relay, const unsigned char *data, size_t length) {
    /* The head's last line end, while the head is still being written. */
    if (relay->stream < NK_LAUNCH_RUN_LOG_HEAD_BYTES) {
        size_t below = NK_LAUNCH_RUN_LOG_HEAD_BYTES - relay->stream < length
            ? (size_t)(NK_LAUNCH_RUN_LOG_HEAD_BYTES - relay->stream) : length;
        for (size_t i = below; i > 0u; i--) {
            if (data[i - 1u] == '\n') {
                relay->head_line_end = relay->stream + i;
                break;
            }
        }
    }
    if (relay->write_error == 0 && relay->file_size + length > NK_LAUNCH_RUN_LOG_MAX_BYTES)
        (void)launch_relay_cut(relay);
    if (launch_relay_write_at(relay, relay->file_size, data, length))
        relay->file_size += length;
    relay->stream += length;
}

/* Queue a line for the reader; the caller holds the mutex. */
static void launch_relay_queue_line(NkOutputRelay *relay, const char *line, size_t length) {
    size_t need = length + 2u;
    for (;;) {
        if (relay->discard || relay->stop) return;
        if (NK_LAUNCH_OUTPUT_QUEUE_BYTES - relay->queue_used >= need) break;
        if (!relay->reader_attached) {
            /* No reader yet: the oldest line makes room, and is counted. */
            unsigned char high = relay->queue[relay->queue_start];
            unsigned char low = relay->queue[(relay->queue_start + 1u) % NK_LAUNCH_OUTPUT_QUEUE_BYTES];
            size_t oldest = ((size_t)high << 8) | low;
            relay->queue_start = (relay->queue_start + oldest + 2u) % NK_LAUNCH_OUTPUT_QUEUE_BYTES;
            relay->queue_used -= oldest + 2u;
            relay->dropped_lines++;
            continue;
        }
        /* The reader takes lines once a frame; the game waits for it. */
        nk_platform_mutex_unlock(relay->mutex);
        nk_platform_sleep_ms(1u);
        nk_platform_mutex_lock(relay->mutex);
    }
    size_t at = (relay->queue_start + relay->queue_used) % NK_LAUNCH_OUTPUT_QUEUE_BYTES;
    relay->queue[at] = (unsigned char)(length >> 8);
    relay->queue[(at + 1u) % NK_LAUNCH_OUTPUT_QUEUE_BYTES] = (unsigned char)(length & 0xffu);
    for (size_t i = 0u; i < length; i++)
        relay->queue[(at + 2u + i) % NK_LAUNCH_OUTPUT_QUEUE_BYTES] = (unsigned char)line[i];
    relay->queue_used += need;
}

static void launch_relay_line_done(NkOutputRelay *relay) {
    if (relay->line_length > 0u && relay->line[relay->line_length - 1u] == '\r') relay->line_length--;
    relay->line[relay->line_length] = '\0';
    /* A runtime's refusal before the first frame is a named line of its own, not an event. */
    if (!relay->line_too_long && !nk_run_log_line_is_mark(relay->line) &&
        (strstr(relay->line, "BOOT_EVENT") != NULL ||
         strstr(relay->line, "SEMANTIC_BOUNDARY: ") != NULL)) {
        nk_platform_mutex_lock(relay->mutex);
        launch_relay_queue_line(relay, relay->line, relay->line_length);
        nk_platform_mutex_unlock(relay->mutex);
    }
    relay->line_length = 0u;
    relay->line_too_long = false;
}

static void launch_relay_feed(NkOutputRelay *relay, const unsigned char *data, size_t length) {
#if defined(NK_RELAY_TEST_SEAMS)
    /* The child can have exited while the pipe still holds its last lines. Serialize
       those with test input, independently of the lock the reader needs to drain. */
    nk_platform_mutex_lock(relay->test_feed);
#endif
    for (size_t i = 0u; i < length; i++) {
        unsigned char ch = data[i];
        if (ch == '\n') {
            launch_relay_line_done(relay);
        } else {
            if (ch != 0u && relay->line_length < NK_LAUNCH_OUTPUT_LINE_MAX) {
                relay->line[relay->line_length++] = (char)ch;
            } else {
                relay->line_too_long = true;
            }
        }
    }
    launch_relay_write(relay, data, length);
#if defined(NK_RELAY_TEST_SEAMS)
    nk_platform_mutex_unlock(relay->test_feed);
#endif
}

static void launch_relay_main(void *argument) {
    NkOutputRelay *relay = (NkOutputRelay *)argument;
    for (;;) {
        nk_platform_mutex_lock(relay->mutex);
        bool stop = relay->stop;
        nk_platform_mutex_unlock(relay->mutex);
        if (stop) break;
        int error = 0;
        long got = nk_platform_output_pipe_read(relay->pipe, relay->read_buffer,
                                                sizeof(relay->read_buffer), LAUNCH_RELAY_POLL_MS,
                                                &error);
        if (got == NK_OUTPUT_PIPE_TIMEOUT) continue;
        if (got == 0) {
            relay->reached_end = true;
            break;
        }
        if (got < 0) {
            relay->read_error = error != 0 ? error : EIO;
            break;
        }
        launch_relay_feed(relay, relay->read_buffer, (size_t)got);
    }
    if (relay->write_error == 0 && fflush(relay->file) != 0) launch_relay_write_failed(relay);
    nk_platform_mutex_lock(relay->mutex);
    relay->done = true;
    nk_platform_mutex_unlock(relay->mutex);
}

/* Open the file and make the relay; the thread starts once the game has. */
static NkOutputRelay *launch_relay_create(const char *path, char *error, size_t error_size) {
    NkOutputRelay *relay = (NkOutputRelay *)calloc(1u, sizeof(*relay));
    if (!relay) {
        snprintf(error, error_size, "No memory for the game's output relay.");
        return NULL;
    }
    relay->mutex = nk_platform_mutex_create();
    relay->file = relay->mutex ? nk_platform_run_file_open(path) : NULL;
    if (!relay->file) {
        int os_error = relay->mutex ? nk_platform_last_os_error() : 0;
        snprintf(error, error_size,
                 "The game's output file could not be opened (OS error %d): %.*s", os_error,
                 (int)(error_size > 80u ? error_size - 80u : 0u), path);
        nk_platform_mutex_destroy(relay->mutex);
        free(relay);
        return NULL;
    }
    /* Whole chunks go to the file as one write each. */
    (void)setvbuf(relay->file, NULL, _IOFBF, LAUNCH_RELAY_CHUNK_BYTES);
    /* What the file already holds (a run file an outer launcher named) stays as the head. */
    int64_t existing = -1;
    if (nk_fseek64(relay->file, 0, SEEK_END) == 0) existing = nk_ftell64(relay->file);
    if (existing < 0) {
        snprintf(error, error_size, "The game's output file could not be read: %.*s",
                 (int)(error_size > 64u ? error_size - 64u : 0u), path);
        fclose(relay->file);
        nk_platform_mutex_destroy(relay->mutex);
        free(relay);
        return NULL;
    }
    for (uint64_t at = 0u; at < (uint64_t)existing && at < NK_LAUNCH_RUN_LOG_HEAD_BYTES;) {
        size_t piece = (uint64_t)existing - at > sizeof(relay->copy_buffer)
            ? sizeof(relay->copy_buffer) : (size_t)((uint64_t)existing - at);
        if (!launch_relay_read_at(relay, at, relay->copy_buffer, piece)) break;
        size_t below = NK_LAUNCH_RUN_LOG_HEAD_BYTES - at < piece
            ? (size_t)(NK_LAUNCH_RUN_LOG_HEAD_BYTES - at) : piece;
        for (size_t i = below; i > 0u; i--) {
            if (relay->copy_buffer[i - 1u] == '\n') {
                relay->head_line_end = at + i;
                break;
            }
        }
        at += piece;
    }
    relay->write_error = 0;
    relay->stream = (uint64_t)existing;
    relay->file_size = (uint64_t)existing;
#if defined(NK_RELAY_TEST_SEAMS)
    relay->test_feed = nk_platform_mutex_create();
    if (!relay->test_feed) {
        snprintf(error, error_size, "No memory for the game's output relay.");
        fclose(relay->file);
        nk_platform_mutex_destroy(relay->mutex);
        free(relay);
        return NULL;
    }
    snprintf(relay->test_path, sizeof(relay->test_path), "%s", path);
    relay->test_next = s_test_live_relays;
    s_test_live_relays = relay;
#endif
    return relay;
}

#if defined(NK_RELAY_TEST_SEAMS)
#undef nk_platform_run_file_open

void nk_launch_test_join_output(NkLaunchSession *session) {
    nk_platform_thread_join(session->output_relay->thread);
    session->output_relay->thread = NULL;
}

bool nk_launch_test_feed_output(const char *run_file_path, const char *bytes, size_t length) {
    for (NkOutputRelay *relay = s_test_live_relays; relay; relay = relay->test_next) {
        if (run_file_path && strcmp(relay->test_path, run_file_path) == 0) {
            launch_relay_feed(relay, (const unsigned char *)bytes, length);
            return true;
        }
    }
    return false;
}
#endif

static void launch_relay_free(NkOutputRelay *relay) {
    if (!relay) return;
#if defined(NK_RELAY_TEST_SEAMS)
    nk_platform_mutex_destroy(relay->test_feed);
    for (NkOutputRelay **link = &s_test_live_relays; *link; link = &(*link)->test_next) {
        if (*link == relay) {
            *link = relay->test_next;
            break;
        }
    }
#endif
    nk_platform_output_pipe_close(relay->pipe);
    if (relay->file) fclose(relay->file);
    nk_platform_mutex_destroy(relay->mutex);
    free(relay);
}

/* Hand the queued lines to fn (NULL drops them); the caller holds the mutex. */
static size_t launch_relay_take(NkOutputRelay *relay, NkLaunchOutputLineFn fn, void *context) {
    size_t taken = 0u;
    char line[NK_LAUNCH_OUTPUT_LINE_MAX + 1u];
    while (relay->queue_used >= 2u) {
        size_t length = ((size_t)relay->queue[relay->queue_start] << 8) |
                        relay->queue[(relay->queue_start + 1u) % NK_LAUNCH_OUTPUT_QUEUE_BYTES];
        for (size_t i = 0u; i < length; i++)
            line[i] = (char)relay->queue[(relay->queue_start + 2u + i) % NK_LAUNCH_OUTPUT_QUEUE_BYTES];
        line[length] = '\0';
        relay->queue_start = (relay->queue_start + length + 2u) % NK_LAUNCH_OUTPUT_QUEUE_BYTES;
        relay->queue_used -= length + 2u;
        taken++;
        if (fn) {
            /* The relay may queue more while fn runs. */
            nk_platform_mutex_unlock(relay->mutex);
            fn(context, line, length);
            nk_platform_mutex_lock(relay->mutex);
        }
    }
    return taken;
}

size_t nk_launch_take_output_lines(NkLaunchSession *session, NkLaunchOutputLineFn fn,
                                   void *context) {
    if (!session || !session->output_relay) return 0u;
    NkOutputRelay *relay = session->output_relay;
    nk_platform_mutex_lock(relay->mutex);
    relay->reader_attached = true;
    size_t taken = launch_relay_take(relay, fn, context);
    nk_platform_mutex_unlock(relay->mutex);
    return taken;
}

void nk_launch_output_finish(NkLaunchSession *session, NkLaunchOutputLineFn fn, void *context,
                             unsigned timeout_ms, NkLaunchOutputReport *report) {
    if (report) memset(report, 0, sizeof(*report));
    if (!session || !session->output_relay) return;
    NkOutputRelay *relay = session->output_relay;
    session->output_relay = NULL;
    unsigned waited = 0u;
    for (;;) {
        nk_platform_mutex_lock(relay->mutex);
        if (!fn) relay->discard = true;
        relay->reader_attached = true;
        (void)launch_relay_take(relay, fn, context);
        bool done = relay->done;
        if (!done && waited >= timeout_ms) relay->stop = true;
        nk_platform_mutex_unlock(relay->mutex);
        if (done || waited >= timeout_ms) break;
        nk_platform_sleep_ms(5u);
        waited += 5u;
    }
    nk_platform_thread_join(relay->thread);
    nk_platform_mutex_lock(relay->mutex);
    (void)launch_relay_take(relay, fn, context);
    nk_platform_mutex_unlock(relay->mutex);
    if (report) {
        report->relayed = true;
        report->reached_end = relay->reached_end;
        report->output_bytes = relay->stream;
        report->file_bytes = relay->file_size;
        report->left_out_bytes = relay->cut ? relay->tail_stream - relay->head_end : 0u;
        report->left_out_events = relay->events_left_out;
        report->dropped_lines = relay->dropped_lines;
        report->write_error = relay->write_error;
        report->read_error = relay->read_error;
    }
    if (relay->file && fclose(relay->file) != 0 && report && report->write_error == 0)
        report->write_error = errno != 0 ? errno : EIO;
    relay->file = NULL;
    launch_relay_free(relay);
}

bool nk_launch_runtime_relays_output(const char *executable_path) {
    return launch_runtime_names(executable_path, NK_OUTPUT_RELAY_VERSION);
}

/* "player-boot-<digits>-<digits>.events", optionally followed by ".online-off": the process
   ID, or -1 when the name is not one of these. */
static int launch_left_behind_pid(const char *name) {
    static const char prefix[] = "player-boot-";
    static const char suffix[] = ".events";
    static const char companion[] = ".online-off";
    if (strncmp(name, prefix, sizeof(prefix) - 1u) != 0) return -1;
    const char *at = name + sizeof(prefix) - 1u;
    long long pid = 0;
    const char *digits = at;
    while (*at >= '0' && *at <= '9') {
        pid = pid * 10 + (*at - '0');
        if (pid > 0x7fffffffLL) return -1;
        at++;
    }
    if (at == digits || *at != '-') return -1;
    digits = ++at;
    while (*at >= '0' && *at <= '9') at++;
    if (at == digits || at - digits > 10) return -1;
    if (strncmp(at, suffix, sizeof(suffix) - 1u) != 0) return -1;
    at += sizeof(suffix) - 1u;
    if (*at != '\0' && strcmp(at, companion) != 0) return -1;
    return (int)pid;
}

typedef struct {
    const char *dir;
    int own_pid;
    unsigned removed;
    unsigned in_use;
    unsigned failed;
} LaunchLeftBehindScan;

static bool launch_left_behind_entry(const char *name, bool is_dir, void *context) {
    LaunchLeftBehindScan *scan = (LaunchLeftBehindScan *)context;
    int pid = launch_left_behind_pid(name);
    if (pid <= 0 || is_dir || pid == scan->own_pid || nk_platform_process_id_running(pid))
        return true;
    char path[NK_MAX_PATH];
    int written = snprintf(path, sizeof(path), "%s%c%s", scan->dir,
                           nk_platform_path_separator(), name);
    if (written <= 0 || (size_t)written >= sizeof(path)) return true;
    switch (nk_platform_remove_left_behind_file(path)) {
        case NK_LEFT_BEHIND_REMOVED: scan->removed++; break;
        case NK_LEFT_BEHIND_HELD: scan->in_use++; break;
        case NK_LEFT_BEHIND_FAILED: scan->failed++; break;
        case NK_LEFT_BEHIND_NOT_PLAIN:
        case NK_LEFT_BEHIND_GONE: break;
    }
    return true;
}

bool nk_launch_remove_left_behind_run_files(const char *cache_dir, int own_process_id,
                                            unsigned *removed, unsigned *in_use,
                                            unsigned *failed) {
    LaunchLeftBehindScan scan;
    memset(&scan, 0, sizeof(scan));
    if (removed) *removed = 0u;
    if (in_use) *in_use = 0u;
    if (failed) *failed = 0u;
    if (!cache_dir || !cache_dir[0]) return false;
    scan.dir = cache_dir;
    scan.own_pid = own_process_id;
    bool listed = nk_platform_list_dir(cache_dir, launch_left_behind_entry, &scan);
    if (removed) *removed = scan.removed;
    if (in_use) *in_use = scan.in_use;
    if (failed) *failed = scan.failed;
    return listed && scan.failed == 0u;
}

/* The game's output goes through the launcher (#3750), so the run file stays bounded and every
   BOOT_EVENT line reaches the player, when the host can carry it, the session (or an outer
   launcher) names a run file, and the runtime in the package hands its output over. A runtime
   built before that writes the file itself, as it always did: the game starts the same way, with
   no bound on the file (output_unbounded), until its package is built again. */
static bool launch_relays_output(NkLaunchSession *session) {
    session->output_unbounded = false;
    char inherited[NK_MAX_PATH];
    if (nk_platform_env_utf8("SR_BOOT_EVENT_FILE", inherited, sizeof(inherited)) <= 0)
        inherited[0] = '\0';
    if (!nk_platform_can_relay_game_output() ||
        (!session->boot_event_file_path[0] && !inherited[0]))
        return false;
    session->output_unbounded = !nk_launch_runtime_relays_output(session->executable_path);
    return !session->output_unbounded;
}

static NkResult launch_start_child(NkLaunchSession *session) {
    if (nk_platform_external_path_too_long(session->executable_path, false) ||
        nk_platform_external_path_too_long(session->working_directory, false)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The path to this game's program is too long. "
                 "Use a shorter data folder, such as C:\\Nakagawa.");
        return NK_ERROR_PATH_TOO_LONG;
    }
    if (!memchr(session->iso_path, '\0', sizeof(session->iso_path))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "iso_path is not NUL-terminated within its native field.");
        return NK_ERROR_INVALID_ISO;
    }
    if (nk_platform_path_is_device(session->iso_path)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Game source ISO path names a Windows device, not a file: %.*s",
                 (int)(sizeof(session->last_error) - 64u), session->iso_path);
        return NK_ERROR_INVALID_ISO;
    }

    /* Revalidate the package and current source media immediately before spawn
       so changed executable/module revisions fail closed. */
    NkRuntimePackageInfo current;
    if (session->package_launch) {
        NkGameEntry identity;
        char gate_error[1024] = "";
        memset(&identity, 0, sizeof(identity));
        snprintf(identity.disc_id, sizeof(identity.disc_id), "%s", session->disc_id);
        snprintf(identity.title_id, sizeof(identity.title_id), "%s", session->title_id);
        snprintf(identity.selected_executable, sizeof(identity.selected_executable), "%s",
                 session->selected_executable);
        snprintf(identity.iso_path, sizeof(identity.iso_path), "%s",
                 session->iso_path);
        identity.is_experimental = session->experimental_package;
        identity.is_showcase_package = session->showcase_package;
        snprintf(identity.enhancement_package_id, sizeof(identity.enhancement_package_id),
                 "%s", session->enhancement_package_id);
        identity.enhancement_hook_only = session->enhancement_hook_only;
        NkRuntimePackageStatus status = nk_launch_validate_runtime_package_for_launch(
            session->package_root, &identity, &session->enhancement_sources, &current,
            gate_error, sizeof(gate_error));
        if (status != NK_RUNTIME_PACKAGE_OK ||
            strcmp(current.package_root, session->working_directory) != 0 ||
            strcmp(current.executable_path, session->executable_path) != 0 ||
            strcmp(current.image_path, session->image_path) != 0) {
            snprintf(session->last_error, sizeof(session->last_error), "%s",
                     gate_error[0] ? gate_error : "Runtime package changed after preparation.");
            return NK_ERROR_INVALID_EXECUTABLE;
        }
    } else {
    /* Legacy direct API identity binding (#366): the session must still name a
       catalog-resolved title and the executable must retain that identity. */
    {
        NkGameEntry identity;
        char gate_error[256];
        memset(&identity, 0, sizeof(identity));
        snprintf(identity.disc_id, sizeof(identity.disc_id), "%s",
                 session->disc_id);
        snprintf(identity.title_id, sizeof(identity.title_id), "%s",
                 session->title_id);
        NkTitleEntrySnapshot bound_snapshot = {0};
        bool bound_found = launch_select_entry(
            &identity, &bound_snapshot, gate_error, sizeof(gate_error));
        const NkTitleEntry *bound_entry = bound_found
            ? &bound_snapshot.entry : NULL;
        if (!bound_entry) {
            snprintf(session->last_error, sizeof(session->last_error), "%s",
                     gate_error);
            nk_title_catalog_snapshot_release(&bound_snapshot);
            return NK_ERROR_UNSUPPORTED_TITLE;
        }
        if (!launch_executable_bound_to_entry(session->executable_path,
                                              bound_entry)) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Resolved executable does not match the selected title "
                     "'%.48s': %.140s",
                     bound_entry->id, session->executable_path);
            nk_title_catalog_snapshot_release(&bound_snapshot);
            return NK_ERROR_INVALID_EXECUTABLE;
        }
        nk_title_catalog_snapshot_release(&bound_snapshot);
    }
    }

    /* A start on a session whose last run's output was never read to its end ends that relay
       first, so no thread or file is left behind. */
    if (session->output_relay) nk_launch_output_finish(session, NULL, NULL, 0u, NULL);
    bool relay_output = launch_relays_output(session);

    /* Build environment variables via runtime provider */
    char env_iso[NK_MAX_PATH + 16];
    char env_boot_path[NK_MAX_EXECUTABLE_PATH + 64];
    char env_fps[32];
    char env_ge[32];
    char env_debug[32];
    char env_scale[32];
    char env_present_scaling[48];
    char env_vsync[32];
    char env_hdr[32];
    char env_dataroot[NK_MAX_PATH + 16];
    char env_loose_content_roots[NK_LAUNCH_LOOSE_ROOTS_ENV_CAPACITY + 32];
    char env_font[NK_MAX_PATH + 16];
    char env_user_data_root[NK_MAX_PATH + 32];
    char env_game_title[NK_MAX_TITLE_LEN + 20];
    char env_host_time_zone[48];
    char env_fs[32];
    char env_memstick[NK_MAX_PATH + 16];
    char env_modules[NK_MAX_PATH * 2 + 32];
    char env_tables[64];
    char env_boot_event[NK_MAX_PATH + 32];
    char env_code_capture[NK_MAX_PATH + 64];
    char env_fullscreen[32];
    char env_volume[32];
    char env_input_profile[NK_MAX_PATH + 32];
    char env_headless_accept_frames[64];
    char env_disc_id[NK_MAX_DISC_ID_LEN + 16];
    char env_ace[sizeof(session->config.ace_spec) + 8];
    char env_ace_report[NK_MAX_PATH + 16];
    char env_captions[NK_MAX_PATH + 40];
    char env_ff_speed[32];
    char env_texpack[NK_MAX_PATH + 24];
    char env_ui_root[NK_MAX_PATH + 16];
    char env_launcher_display[96];
    char env_language[40];
    char env_nickname[sizeof(session->config.nickname) + 16];
    char env_adhoc_enabled[32];
    char env_adhoc_server[sizeof(session->config.online_play_server) + 24];
    char env_adhoc_offset[32];
    char env_adhoc_off_file[NK_MAX_PATH + 32];
    char env_offline_file[NK_OFFLINE_FILE_MAX + 32u];
    char env_local_play_host[sizeof(session->config.local_play_host) + 24];
    char env_adhoc_build[40];
    char env_guest_memory_channel[NK_GUEST_MEMORY_CHANNEL_NAME_MAX + 32u];
    char env_cheats_file[NK_MAX_PATH + 24];
    char env_cheats_choices[NK_MAX_PATH + 24];
    char env_record[NK_MAX_PATH + 16];
    char sep = nk_platform_path_separator();

    if (!memchr(session->config.guest_memory_channel, '\0',
                sizeof session->config.guest_memory_channel)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The local guest-memory channel name is not terminated.");
        return NK_ERROR_GENERIC;
    }

    if (!memchr(session->config.ace_spec, '\0', sizeof(session->config.ace_spec))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The Ace specification is not terminated.");
        return NK_ERROR_GENERIC;
    }

    if (session->config.fps_cap == -1) {
        snprintf(env_fps, sizeof(env_fps), "SR_FPS_CAP=native");
    } else {
        snprintf(env_fps, sizeof(env_fps), "SR_FPS_CAP=%d", session->config.fps_cap);
    }
    snprintf(env_ge, sizeof(env_ge), "SR_GPU_GE=%s", NK_PLAY_GPU_GE);
    /* Authentic draws at the PSP's own size, whoever built the session and whatever it asks (#6091). */
    snprintf(env_scale, sizeof(env_scale), "SR_RESOLUTION_SCALE=%d",
             launch_is_authentic(session) ? 1 : session->config.resolution_scale);
    snprintf(env_present_scaling, sizeof(env_present_scaling), "SR_PRESENT_SCALING=%s",
             session->config.present_scaling == NK_PRESENT_SCALING_INTEGER ? "integer" :
             session->config.present_scaling == NK_PRESENT_SCALING_BILINEAR ? "bilinear" : "sharp");
    snprintf(env_vsync, sizeof(env_vsync), "SR_VSYNC=%d", session->config.vsync ? 1 : 0);
    snprintf(env_fullscreen, sizeof(env_fullscreen), "SR_FULLSCREEN=%d",
             session->config.fullscreen ? 1 : 0);
    snprintf(env_volume, sizeof(env_volume), "SR_MASTER_VOLUME=%d",
             session->config.master_volume);
    snprintf(env_fs, sizeof(env_fs), "SR_FSDIR=fs");
    snprintf(env_memstick, sizeof(env_memstick), "SR_MEMSTICK=%s", session->memstick_root);
    /* The shared stick (#2744): held from here for the game's lifetime, made READY first, and
       the game's claims record named to the runtime. An explicit SR_MEMSTICK is the caller's
       own stick and takes none of this. */
    char env_saves_claims[NK_MAX_PATH + 32];
    env_saves_claims[0] = '\0';
    if (session->shared_stick_saves[0]) {
        NkMemstickPaths shared_paths;
        if (!nk_memstick_layout_paths(session->shared_stick_saves, &shared_paths)) {
            snprintf(session->last_error, sizeof(session->last_error), "SAVES_LAYOUT_IO");
            return NK_ERROR_IO;
        }
        if (strcmp(session->memstick_root, shared_paths.stick) == 0) {
            if (!launch_stick_acquire(session, &shared_paths)) return NK_ERROR_IO;
            char claims[NK_MAX_PATH];
            if (nk_memstick_claims_disc_id_valid(session->disc_id) &&
                nk_memstick_claims_file(shared_paths.saves, session->disc_id, claims)) {
                snprintf(env_saves_claims, sizeof(env_saves_claims), "SR_SAVES_CLAIMS=%s",
                         claims);
            }
        }
    }
    snprintf(env_tables, sizeof(env_tables), "PSP_VFPU_TABLES=assets%cvfpu", sep);

    const char *envp[101];
    int env_count = 0;
    /* An empty value masks an inherited ISO for staged sessions with no ISO. */
    snprintf(env_iso, sizeof(env_iso), "PSP_ISO=%s", session->iso_path);
    envp[env_count++] = env_iso;
    char env_digest[sizeof(session->disc_digest) + 16];
    snprintf(env_digest, sizeof(env_digest), "SR_DISC_DIGEST=%.112s", session->disc_digest);
    envp[env_count++] = env_digest;
    snprintf(env_boot_path, sizeof(env_boot_path), "SR_BOOT_PATH=");
    const char *boot_executable = session->boot_executable[0]
        ? session->boot_executable : session->selected_executable;
    /* An imported homebrew program (#2143) runs from its Memory Stick folder, as on a PSP:
     * the folder the import copied beside its disc image is put on the title's Memory Stick
     * (only what the stick lacks, so the program's own writes stay), and the program is
     * booted as ms0:/PSP/GAME/<folder>/EBOOT.PBP, the path its start-up code takes its
     * working folder from (nk_pbp_homebrew.h). */
    char homebrew_folder[NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 1u];
    homebrew_folder[0] = '\0';
    if (session->iso_path[0]) {
        NkPbpHomebrewView view = nk_pbp_homebrew_find_view(session->iso_path, homebrew_folder,
                                                           sizeof(homebrew_folder));
        /* Room for the seed's longest sentence: a path of up to 400 characters, then the
         * reason. The reason is the part the player needs, so it is never cut. */
        char problem[1024] = "";
        if (view == NK_PBP_HB_VIEW_MISSING) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "The homebrew program in %.300s has no copy of its Memory Stick folder "
                     "beside it (it was added before Nakagawa kept one, or the copy was "
                     "removed). Add the program's EBOOT.PBP again.", session->iso_path);
            return NK_ERROR_FILE_NOT_FOUND;
        }
        if (view == NK_PBP_HB_VIEW_BROKEN) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "The homebrew program's Memory Stick folder beside %.300s is damaged. "
                     "Add the program's EBOOT.PBP again.", session->iso_path);
            return NK_ERROR_FILE_NOT_FOUND;
        }
        if (view == NK_PBP_HB_VIEW_FOUND && session->shared_stick_lock.held) {
            /* A PSP/GAME folder of that name that another program owns is never seeded over;
               another version from the same place takes it over. */
            NkPbpHomebrewStickOwner owned = nk_pbp_homebrew_stick_owner(
                session->iso_path, homebrew_folder, session->memstick_root);
            if (owned == NK_PBP_HB_STICK_OTHER_PROGRAM || owned == NK_PBP_HB_STICK_UNREADABLE) {
                char occupant[NK_MAX_TITLE_LEN + NK_PBP_HOMEBREW_FOLDER_NAME_MAX + 16u];
                /* What could not be read is not called another program's. */
                if (owned == NK_PBP_HB_STICK_OTHER_PROGRAM) {
                    nk_pbp_homebrew_stick_occupant(homebrew_folder, session->memstick_root,
                                                   occupant, sizeof(occupant));
                } else {
                    snprintf(occupant, sizeof(occupant), "PSP/GAME/%s", homebrew_folder);
                }
                snprintf(session->last_error, sizeof(session->last_error),
                         "HOMEBREW_FOLDER_TAKEN: %s", occupant);
                return NK_ERROR_ALREADY_EXISTS;
            }
        }
        if (view == NK_PBP_HB_VIEW_FOUND &&
            !nk_pbp_homebrew_seed_memstick(session->iso_path, homebrew_folder,
                                           session->memstick_root, problem, sizeof(problem))) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "The homebrew program's folder could not be put on its Memory Stick: "
                     "%s", problem);
            return NK_ERROR_IO;
        }
    }
    if (homebrew_folder[0]) {
        int written = snprintf(env_boot_path, sizeof(env_boot_path),
                               "SR_BOOT_PATH=ms0:/PSP/GAME/%s/EBOOT.PBP", homebrew_folder);
        if (written <= 0 || (size_t)written >= sizeof(env_boot_path)) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Selected executable has no safe PSP boot path.");
            return NK_ERROR_INVALID_EXECUTABLE;
        }
    } else if (session->iso_path[0] && boot_executable[0]) {
        if (!launch_boot_path_env(boot_executable, env_boot_path,
                                  sizeof(env_boot_path))) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Selected executable has no safe PSP boot path.");
            return NK_ERROR_INVALID_EXECUTABLE;
        }
    }
    envp[env_count++] = env_boot_path;
    envp[env_count++] = env_fps;
    envp[env_count++] = env_ge;
    envp[env_count++] = env_scale;
    envp[env_count++] = env_present_scaling;
    /* The presentation and the movie upscaler are set from the chosen mode, never inherited: an
       authentic session (no enhanced build, Ace Mode off) always runs them off
       (docs/ENHANCEMENT_CONTRACT.md section 10.1); an enhanced or Ace Mode session follows the settings. */
    {
        bool authentic = launch_is_authentic(session);
        envp[env_count++] = !authentic && session->config.present_upscale == NK_PRESENT_UPSCALE_FSR1
                                ? "SR_PRESENT_UPSCALE=fsr1" : "SR_PRESENT_UPSCALE=off";
        const int movie = authentic ? NK_MOVIE_UPSCALE_OFF : session->config.movie_upscale;
        envp[env_count++] = movie == NK_MOVIE_UPSCALE_ANIME4K ? "SR_MOVIE_UPSCALE=anime4k"
                          : movie == NK_MOVIE_UPSCALE_FSR1    ? "SR_MOVIE_UPSCALE=fsr1"
                                                              : "SR_MOVIE_UPSCALE=off";
        /* HDR output (#2298) and low latency (#2299) are Enhanced parts too: the same rule. One
           inherited value is kept, with the part on or off: SR_LOW_LATENCY=measure, which has no
           setting and only counts the queued frames (docs/SETUP.md). */
        if (authentic || session->config.hdr_nits <= 0) snprintf(env_hdr, sizeof(env_hdr), "SR_HDR=off");
        else snprintf(env_hdr, sizeof(env_hdr), "SR_HDR=%d", session->config.hdr_nits);
        envp[env_count++] = env_hdr;
        const char *latency = getenv("SR_LOW_LATENCY");
        if (authentic) envp[env_count++] = "SR_LOW_LATENCY=off";
        else if (latency && strcmp(latency, "measure") == 0) envp[env_count++] = "SR_LOW_LATENCY=measure";
        else envp[env_count++] = session->config.low_latency ? "SR_LOW_LATENCY=on" : "SR_LOW_LATENCY=off";
    }
    envp[env_count++] = env_vsync;
    /* Preserve inherited experiments until the player chooses each switch. */
    if (session->config.gpu_kill_variants_set)
        envp[env_count++] = session->config.gpu_kill_variants ? "SR_GPU_KILL_VARIANTS=1" : "SR_GPU_KILL_VARIANTS=0";
    if (session->config.gpu_prewarm_set)
        envp[env_count++] = session->config.gpu_prewarm ? "SR_GPU_PREWARM=1" : "SR_GPU_PREWARM=0";
    if (session->config.gpu_startup_check_set)
        envp[env_count++] = session->config.gpu_startup_check ? "SR_GPU_STARTUP_CHECK=1" : "SR_GPU_STARTUP_CHECK=0";
    /* Always set, as the display settings are, so an inherited value never pauses a game. */
    envp[env_count++] = session->config.pause_in_background ? "SR_PAUSE_IN_BACKGROUND=1"
                                                            : "SR_PAUSE_IN_BACKGROUND=0";
    envp[env_count++] = env_fs;
    envp[env_count++] = env_fullscreen;
    /* A game the player starts needs its window: with no presenter to open one, the runtime
       stops by name before the game starts (#5083) rather than run with nothing on screen. A
       headless acceptance launch keeps its own refusal. Always exported, so an inherited value
       cannot change it. */
    envp[env_count++] = session->config.headless_accept_presented_frames > 0u
        ? "SR_WINDOW_REQUIRED=0" : "SR_WINDOW_REQUIRED=1";
    /* The display the game window opens on, windowed or fullscreen: the one that
       holds the launcher window. Always exported, so an inherited value cannot
       move the window; empty when the launcher does not know its display. */
    {
        const int *b = session->config.launcher_display_bounds;
        if (b[2] > 0 && b[3] > 0) {
            snprintf(env_launcher_display, sizeof(env_launcher_display),
                     "SR_LAUNCHER_DISPLAY_BOUNDS=%d,%d,%d,%d", b[0], b[1], b[2], b[3]);
        } else {
            snprintf(env_launcher_display, sizeof(env_launcher_display),
                     "SR_LAUNCHER_DISPLAY_BOUNDS=");
        }
        envp[env_count++] = env_launcher_display;
    }
    envp[env_count++] = env_volume;
    /* Always set, so an inherited value cannot opt a launch in. On only for an
       enhanced build with a timing package, the one variant whose rewritten sites
       read it (docs/ENHANCEMENT_CONTRACT.md section 9.1); the authentic package and
       a build of a code-hook package alone, whose site runs on its own SR_ACE key
       (section 11.3.6), always run with it off. */
    envp[env_count++] = session->config.timing_enabled && session->enhancement_package_id[0] &&
                        !session->enhancement_hook_only
        ? "SR_EXPERIMENTAL_60HZ=1" : "SR_EXPERIMENTAL_60HZ=0";
    /* Likewise developer mode (#314): the game's developer HUD and pause pages follow the
       launcher's setting, never an inherited value. */
    envp[env_count++] = session->config.developer_mode ? "SR_DEVELOPER_MODE=1" : "SR_DEVELOPER_MODE=0";
    /* Go offline (#4959): the switch's file, which the game's nk_offline() looks for itself, so it
       leaves also when another launcher turns the switch on. Always exported, so an inherited name
       never counts. */
    snprintf(env_offline_file, sizeof(env_offline_file), "SR_OFFLINE_FILE=%s", nk_offline_file());
    envp[env_count++] = env_offline_file;
    /* Online ad hoc play (#1139): off unless opted in with a syntactically valid server spec,
       always exported so an inherited value can never opt a launch in. */
    {
        bool adhoc_ok = !session->config.offline && session->config.online_play &&
                        session->config.online_play_port_offset <= 65535u &&
                        nk_adhoc_relay_parse_server(session->config.online_play_server,
                                                    NULL, 0u, NULL, NULL);
        char off_path[NK_MAX_PATH + sizeof(".online-off")];
        /* With the switch off, a package built before it would let in those the player keeps out. It
           is not started that way. */
        if (adhoc_ok && !session->config.adhoc_cross_play &&
            !launch_runtime_reads_cross_play(session->executable_path)) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "\"Play with PSP and PPSSPP players\" is off, but this game's package was built before "
                     "that switch existed and would ignore it. Rebuild the package, or turn the switch on.");
            return NK_ERROR_GENERIC;
        }
        snprintf(env_adhoc_enabled, sizeof(env_adhoc_enabled), "SR_ADHOC_ENABLED=%s",
                 adhoc_ok ? "1" : "0");
        snprintf(env_adhoc_server, sizeof(env_adhoc_server), "SR_ADHOC_SERVER=%s",
                 adhoc_ok ? session->config.online_play_server : "");
        if (adhoc_ok)
            snprintf(env_adhoc_offset, sizeof(env_adhoc_offset), "SR_ADHOC_PORT_OFFSET=%u",
                     (unsigned)session->config.online_play_port_offset);
        else
            snprintf(env_adhoc_offset, sizeof(env_adhoc_offset), "SR_ADHOC_PORT_OFFSET=");
        /* The file the launcher creates when the user turns Online play off during this run;
           empty (masking an inherited one) when off or when the run has no boot event file. */
        if (!adhoc_ok || !nk_launch_adhoc_off_path(session->boot_event_file_path, off_path,
                                                   sizeof(off_path))) {
            off_path[0] = '\0';
        }
        snprintf(env_adhoc_off_file, sizeof(env_adhoc_off_file), "SR_ADHOC_OFF_FILE=%s", off_path);
        /* Local play (#4085): this game hosts only with online play on for the launch and a
           host address that may host and is the server's own; else empty, so nothing listens. */
        uint32_t hosted = 0u, served = 0u;
        unsigned prefix = 0u;
        const bool hosting = adhoc_ok && session->config.local_play_host[0] != '\0' &&
                             nk_relay_parse_ipv4_prefix(session->config.local_play_host, &hosted,
                                                        &prefix) &&
                             nk_relay_lan_address_ok(hosted, prefix, NULL) &&
                             nk_relay_parse_ipv4(session->config.online_play_server, &served) &&
                             served == hosted;
        snprintf(env_local_play_host, sizeof(env_local_play_host), "SR_LOCAL_PLAY_HOST=%s",
                 hosting ? session->config.local_play_host : "");
        envp[env_count++] = env_adhoc_enabled;
        /* Nakagawa's mark on the name (#5842): never for a game that hosts Local play. */
        envp[env_count++] = adhoc_ok && session->config.online_play_name_mark && !hosting
            ? "SR_ADHOC_NAME_MARK=1" : "SR_ADHOC_NAME_MARK=0";
        envp[env_count++] = env_adhoc_server;
        envp[env_count++] = env_adhoc_offset;
        envp[env_count++] = env_adhoc_off_file;
        envp[env_count++] = env_local_play_host;
        char build[17] = "";
        if (adhoc_ok) launch_adhoc_build(session, build);
        snprintf(env_adhoc_build, sizeof(env_adhoc_build), "SR_ADHOC_BUILD=%s", build);
        envp[env_count++] = env_adhoc_build;
        envp[env_count++] = adhoc_ok && session->config.adhoc_room_tag ? "SR_ADHOC_ROOM_TAG=1"
                                                                       : "SR_ADHOC_ROOM_TAG=0";
        envp[env_count++] = !adhoc_ok ? "SR_ADHOC_CROSS_PLAY="
                            : session->config.adhoc_cross_play ? "SR_ADHOC_CROSS_PLAY=1"
                                                               : "SR_ADHOC_CROSS_PLAY=0";
    }
    envp[env_count++] = session->config.render_scale_not_kept ? "SR_RENDER_SCALE_NOT_KEPT=1"
                                                              : "SR_RENDER_SCALE_NOT_KEPT=0";
    /* The overlay resolves Automatic against the system as it draws, just like the launcher. On
       Android the launcher has already turned it into on or off (player_app_launch_begin). */
    envp[env_count++] = session->config.reduce_motion == NK_REDUCE_MOTION_ON ? "SR_REDUCE_MOTION=on"
        : session->config.reduce_motion == NK_REDUCE_MOTION_OFF ? "SR_REDUCE_MOTION=off"
        : "SR_REDUCE_MOTION=system";
    envp[env_count++] = session->config.high_contrast_focus == NK_HIGH_CONTRAST_FOCUS_ON
        ? "SR_HIGH_CONTRAST_FOCUS=on"
        : session->config.high_contrast_focus == NK_HIGH_CONTRAST_FOCUS_OFF
            ? "SR_HIGH_CONTRAST_FOCUS=off" : "SR_HIGH_CONTRAST_FOCUS=system";
    envp[env_count++] = session->config.confirm_button == NK_CONFIRM_BUTTON_EAST
        ? "SR_CONFIRM_BUTTON=east" : "SR_CONFIRM_BUTTON=south";
    /* And Ace Mode (src/rt/ace.h): "off" unless the player resolved it on for this title. The
       acceptance route needs an authentic run, so a session with it refuses an Ace line. */
    {
        const char *ace = session->config.ace_spec[0] ? session->config.ace_spec : "off";
        bool ace_on = strcmp(ace, "off") != 0;
        if (ace_on && session->config.headless_accept_presented_frames > 0u) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "Enhanced or Ace is on; the acceptance checkpoint needs an Authentic run.");
            return NK_ERROR_GENERIC;
        }
        const char *load_auto = ace_on ? launch_ace_auto_field(ace) : NULL;
        if (load_auto) {
            snprintf(env_ace, sizeof(env_ace), "SR_ACE=%.*s%s", (int)(load_auto - ace), ace,
                     load_auto + sizeof(k_ace_auto_field) - 1u);
        } else {
            snprintf(env_ace, sizeof(env_ace), "SR_ACE=%s", ace);
        }
        envp[env_count++] = env_ace;
        /* One file can name every movie. Never inherit a different file from the parent. */
        if (ace_on && strstr(ace, ";captions=on") && session->user_data_root[0]) {
            snprintf(env_captions, sizeof(env_captions), "SR_MOVIE_CAPTIONS=%s%ccaptions.txt",
                     session->user_data_root, nk_platform_path_separator());
            envp[env_count++] = env_captions;
        } else {
            envp[env_count++] = "SR_MOVIE_CAPTIONS=";
        }
        envp[env_count++] = load_auto ? "SR_ACE_LOAD_AUTO=1" : "SR_ACE_LOAD_AUTO=0";
        const int ff_speed = session->config.fast_forward_speed;
        snprintf(env_ff_speed, sizeof(env_ff_speed), "SR_FAST_FORWARD_SPEED=%d",
                 ace_on && ff_speed >= 2 && ff_speed <= 8 ? ff_speed : 3);
        envp[env_count++] = env_ff_speed;
        /* Always set too: empty unless this Ace run has a report path, so an inherited path
           can never receive (and replace a file with) the runtime's report. */
        snprintf(env_ace_report, sizeof(env_ace_report), "SR_ACE_REPORT=%s",
                 ace_on ? session->config.ace_report_path : "");
        envp[env_count++] = env_ace_report;
        /* The texture pack's folder, also always set: the title's own pack while the line turns
           texpack on, else empty, so an inherited SR_TEX_REPLACE never reaches the runtime. */
        snprintf(env_texpack, sizeof(env_texpack), "SR_TEX_REPLACE=%s",
                 ace_on && strstr(ace, ";texpack=on") ? session->config.texpack_dir : "");
        envp[env_count++] = env_texpack;
        /* The texture dump (#1880) is started by the player, from the pause menu, in the run it
           is for: always exported empty, so an SR_TEX_DUMP=1 left in the environment never makes
           every game the library starts write its textures. A runtime started by hand still
           reads it (a developer's or a script's switch). */
        envp[env_count++] = "SR_TEX_DUMP=";
        /* The variables a launch-line key replaced (src/rt/ace.c, k_ace_retired_env): a runtime
           refuses to start while one is set. That is right for a run started by hand; for a game
           the library starts, one left in the player's environment would stop every title,
           Authentic ones too, and the settings are what count there. Always exported empty, so
           the child never inherits one. A name added to the runtime's list is added here. */
        envp[env_count++] = "SR_GLYPHS=";
        envp[env_count++] = "SR_TEX_SCALE=";
        envp[env_count++] = "SR_SMART_2D=";
    }
    if (session->config.headless_accept_presented_frames > 0u) {
        snprintf(env_headless_accept_frames, sizeof(env_headless_accept_frames),
                 "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES=%u",
                 session->config.headless_accept_presented_frames);
        envp[env_count++] = env_headless_accept_frames;
        /* This route requires a real presenter. Clear inherited offscreen
           selections so the runtime chooses the host window backend. */
        envp[env_count++] = "SR_VIDEO=";
        envp[env_count++] = "SDL_VIDEODRIVER=";
        envp[env_count++] = "SDL_VIDEO_DRIVER=";
    }
    /* A session assembled by hand rather than by nk_launch_prepare_session may
       carry no resolved root; leaving SR_MEMSTICK unset lets the runtime apply
       its own default instead of being pointed at an empty path. */
    if (session->memstick_root[0]) {
        envp[env_count++] = env_memstick;
    }
    /* Only a shared-stick launch records its claims; any other masks an inherited value. */
    envp[env_count++] = env_saves_claims[0] ? env_saves_claims : "SR_SAVES_CLAIMS";
    envp[env_count++] = env_tables;

    /* SR_DATAROOT, SR_FONTDIR, SR_MODULE_DIR and NK_INPUT_PROFILE are always
       named: the session's value, or the bare name, which removes the variable
       from the child's environment. Both backends start the child from the
       launcher's environment, so a value a developer shell exported would
       otherwise reach every title that resolves none of its own. */
    if (session->dataroot_path[0]) {
        snprintf(env_dataroot, sizeof(env_dataroot), "SR_DATAROOT=%s", session->dataroot_path);
        envp[env_count++] = env_dataroot;
    } else {
        envp[env_count++] = "SR_DATAROOT";
    }
    /* Empty explicitly masks any inherited title's bindings in a generic or
       legacy launch. Each row is host-path<TAB>mount<TAB>precedence<NEWLINE>. */
    snprintf(env_loose_content_roots, sizeof(env_loose_content_roots),
             "SR_LOOSE_CONTENT_ROOTS=%s", session->loose_content_roots);
    envp[env_count++] = env_loose_content_roots;
    if (session->font_dir[0]) {
        snprintf(env_font, sizeof(env_font), "SR_FONTDIR=%s", session->font_dir);
        envp[env_count++] = env_font;
    } else {
        envp[env_count++] = "SR_FONTDIR";
    }
    /* The per-user data directory the user-imported fonts live under. Always exported, cache or not, so
     * the runtime reads the root the launcher resolved and never its own platform default (which differs
     * under --user-data-root). An empty value masks an inherited one; the runtime names it and skips the
     * user source rather than falling back. */
    snprintf(env_user_data_root, sizeof(env_user_data_root), "SR_USER_DATA_ROOT=%s",
             session->user_data_root);
    envp[env_count++] = env_user_data_root;
    /* The console nickname (#2197), always exported so an inherited value cannot name it. */
    snprintf(env_nickname, sizeof(env_nickname), "SR_NICKNAME=%s", session->config.nickname);
    envp[env_count++] = env_nickname;
    snprintf(env_language, sizeof(env_language), "SR_GAME_LANGUAGE=%d", session->config.game_language);
    envp[env_count++] = env_language;
    snprintf(env_guest_memory_channel, sizeof env_guest_memory_channel,
             "SR_GUEST_MEMORY_CHANNEL=%s", session->config.guest_memory_channel);
    envp[env_count++] = env_guest_memory_channel;
    /* Cheats (#2639, src/rt/cheats.h): the switch, the file and the saved choices, all always
       exported so an inherited value cannot turn them on or name a file. The acceptance checkpoint is evidence
       of the game as it is, so a session with one refuses to launch with cheats on. */
    {
        char cheats_file[NK_MAX_PATH];
        char cheats_choices[NK_MAX_PATH];
        cheats_file[0] = '\0';
        cheats_choices[0] = '\0';
        if (session->config.cheats) {
            if (session->config.headless_accept_presented_frames > 0u) {
                snprintf(session->last_error, sizeof(session->last_error),
                         "Cheats are on; the acceptance checkpoint needs a run without them.");
                return NK_ERROR_GENERIC;
            }
            /* A package built before cheats existed would start, apply nothing and say
               nothing. It is not started that way. */
            if (!nk_launch_runtime_reads_cheats(session->executable_path)) {
                snprintf(session->last_error, sizeof(session->last_error),
                         "Cheats are on, but this game's package was built before cheats existed "
                         "and would ignore them. Rebuild the package to use cheats, or turn cheats off.");
                return NK_ERROR_GENERIC;
            }
            (void)launch_cheats_file(session, cheats_file, sizeof(cheats_file));
            /* The Cheats panel's saved choices for the list this launch reads (nk_cheats.h), when
               there are any and the file is the title's own or the database's: a file the session names
               (--cheats-file) is read as it is written. A package built before the choices
               existed would read the cheat file and ignore them. It is not started that way. */
            if (!session->config.cheats_file[0]) {
                (void)nk_launch_saved_cheat_choices(session->user_data_root, session->disc_id, cheats_file,
                                                    cheats_choices, sizeof(cheats_choices));
            }
            if (cheats_choices[0] && !nk_launch_runtime_reads_cheat_choices(session->executable_path)) {
                snprintf(session->last_error, sizeof(session->last_error),
                         "Cheats are on with choices from the Cheats panel, but this game's package was "
                         "built before the panel existed and would ignore them. Rebuild the package, or "
                         "turn cheats off.");
                return NK_ERROR_GENERIC;
            }
        }
        envp[env_count++] = session->config.cheats ? "SR_CHEATS=1" : "SR_CHEATS=0";
        snprintf(env_cheats_file, sizeof(env_cheats_file), "SR_CHEATS_FILE=%s", cheats_file);
        envp[env_count++] = env_cheats_file;
        snprintf(env_cheats_choices, sizeof(env_cheats_choices), "SR_CHEATS_CHOICES=%s", cheats_choices);
        envp[env_count++] = env_cheats_choices;
    }
    /* Record this run while a person plays it (#4969, src/rt/replay_checkpoint.h). A checkpoint
       hashes all of the game's memory, which holds the game up for a moment, so it is taken once
       a minute. The other recording modes refuse to share a run with it: an inherited one is
       cleared. With no recording nothing here is exported, and a developer's own SR_RECORD in the
       launcher's environment works as before. */
    if (session->config.record_path[0]) {
        if (session->config.cheats || session->config.online_play ||
            session->config.headless_accept_presented_frames > 0u) {
            snprintf(session->last_error, sizeof(session->last_error),
                     "A recorded run needs cheats and online play off, and is never an acceptance checkpoint.");
            return NK_ERROR_GENERIC;
        }
        snprintf(env_record, sizeof(env_record), "SR_RECORD=%s", session->config.record_path);
        envp[env_count++] = env_record;
        envp[env_count++] = "SR_RECORD_PLAYED=1";
        envp[env_count++] = "SR_DETERMINISTIC_CLOCK=1";
        envp[env_count++] = "SR_REPLAY_CHECKPOINT_EVERY=3600";
        envp[env_count++] = "SR_REPLAY";
        envp[env_count++] = "SR_SAVESTATE_DIR";
        envp[env_count++] = "SR_SAVESTATE_AT";
        envp[env_count++] = "SR_LOADSTATE";
    }
    /* What the pause overlay shows and draws with, beside the game's name (SR_GAME_TITLE
     * below): the disc ID and the player's folder for the UI fonts. Always exported, so an
     * empty value masks an inherited one instead of naming another game. */
    snprintf(env_disc_id, sizeof(env_disc_id), "SR_DISC_ID=%s", session->disc_id);
    envp[env_count++] = env_disc_id;
    snprintf(env_ui_root, sizeof(env_ui_root), "SR_UI_ROOT=%s", session->ui_root);
    envp[env_count++] = env_ui_root;

    /* The user's own disc title (PARAM.SFO TITLE) for the window caption and the pause overlay; the
     * runtime sanitises it (sr_window_title_sanitize in src/rt/recomp.h). Always exported so an inherited value cannot
     * name another game. */
    snprintf(env_game_title, sizeof(env_game_title), "SR_GAME_TITLE=%s", session->game_title);
    envp[env_count++] = env_game_title;

    /* The host's local time zone, which the runtime adopts as the console's time zone and
     * daylight-saving setting on the first run only: when the per-user registry overlay does not
     * exist yet, or is invalid and is moved to system.json.corrupt; never over an overlay that
     * cannot be read (#1382, hle.c sreg_ensure_loaded and sreg_seed_host_time_zone). Empty when
     * the host does not say, which also masks an inherited value; the runtime then keeps its
     * measured seed. */
    {
        int zone_minutes = 0;
        bool daylight = false;
        if (nk_platform_local_time_zone(&zone_minutes, &daylight)) {
            snprintf(env_host_time_zone, sizeof(env_host_time_zone), "SR_HOST_TIME_ZONE=%d,%d",
                     zone_minutes, daylight ? 1 : 0);
        } else {
            snprintf(env_host_time_zone, sizeof(env_host_time_zone), "SR_HOST_TIME_ZONE=");
        }
        envp[env_count++] = env_host_time_zone;
    }

    /* A setup transaction promotes already-decrypted support modules below
     * the selected game's private root. Tell the runtime's late-import loader
     * where that exact tree lives; otherwise it falls back to the repository
     * development path and silently ignores the modules just staged. */
    char package_modules[NK_MAX_PATH * 2];
    bool module_dir_named = false;
    bool have_package_modules = session->package_launch && session->working_directory[0] &&
        launch_join_path(session->working_directory, "modules", package_modules,
                         sizeof(package_modules)) &&
        nk_platform_dir_exists(package_modules);
    if (have_package_modules) {
        /* A runtime package ships the decrypted guest modules it was compiled
         * against (build-package copies them into <package>/modules under their
         * manifest names); those are the ones this runtime must load. */
        int module_written = snprintf(env_modules, sizeof(env_modules),
                                      "SR_MODULE_DIR=%s", package_modules);
        if (module_written > 0 && (size_t)module_written < sizeof(env_modules)) {
            envp[env_count++] = env_modules;
            module_dir_named = true;
        }
    } else if (session->prepared_root[0]) {
        char module_dir[NK_MAX_PATH * 2];
        if (launch_join_path(session->prepared_root, "EXTRACTED/decrypted",
                             module_dir, sizeof(module_dir))) {
            int module_written = snprintf(env_modules, sizeof(env_modules),
                                          "SR_MODULE_DIR=%s", module_dir);
            if (module_written > 0 && (size_t)module_written < sizeof(env_modules)) {
                envp[env_count++] = env_modules;
                module_dir_named = true;
            }
        }
    }
    if (!module_dir_named) {
        envp[env_count++] = "SR_MODULE_DIR";
    }

    /* The player resolves the effective host input mapping for the disc being
       launched (#520); a per-title entry becomes its own profile file handed to
       the child here, so two discs in one session can use different mappings. */
    if (nk_launch_format_input_profile_env(session, env_input_profile,
                                          sizeof(env_input_profile))) {
        envp[env_count++] = env_input_profile;
    } else {
        envp[env_count++] = "NK_INPUT_PROFILE";
    }

    if (session->config.benchmark_mode) {
        snprintf(env_debug, sizeof(env_debug), "SR_DEBUG=0x20");
        envp[env_count++] = env_debug;
    } else {
        /* A normal player launch clears SR_NOVBPACE from the child environment
           so an inherited diagnostic turbo mode does not leak into the game (#643). */
        envp[env_count++] = "SR_NOVBPACE";
    }

    /* Player launches use this event file so startup milestones and named
       stops survive child exit without relying on platform-specific stderr. */
    /* An inherited SR_BOOT_EVENT_FILE is read through the UTF-8 environment
       reader, as SR_MEMSTICK is: it becomes the child's output log, which the
       spawn converts as UTF-8. */
    char inherited_boot_event[NK_MAX_PATH];
    if (nk_platform_env_utf8("SR_BOOT_EVENT_FILE", inherited_boot_event,
                             sizeof(inherited_boot_event)) <= 0) {
        inherited_boot_event[0] = '\0';
    }
    const char *boot_event_path = session->boot_event_file_path[0]
        ? session->boot_event_file_path : inherited_boot_event;
    if (boot_event_path && *boot_event_path) {
        int w = snprintf(env_boot_event, sizeof(env_boot_event),
                         "SR_BOOT_EVENT_FILE=%s", boot_event_path);
        if (w > 0 && (size_t)w < sizeof(env_boot_event)) {
            envp[env_count++] = env_boot_event;
        }
    }
    /* An Authentic game doesn't inherit a developer's switch that changes what it draws, plays or has
       for memory (#6091): a bare name takes it out of the child's environment. A runtime started by
       hand still reads them. test_player_state fails on a switch that is neither here nor on its list
       of those an Authentic run may inherit. */
    if (launch_is_authentic(session)) {
        static const char *const k_authentic_drops[] = {
            "SR_GPU_SCALE",         /* the runtime reads it before SR_RESOLUTION_SCALE */
            "SR_NO2DZ", "SR_NOATEST", "SR_NOBILINEAR", "SR_NOCULL", "SR_NOFOG", "SR_NOLIGHT",
            "SR_GPU_NORTT",         /* the picture without one of the PSP's drawing steps */
            "SR_NOH264",            /* no movies */
            "SR_REAL_MODULE_START", /* which of the game's own modules start */
            "SR_ALLOC_MAX", "SR_BREAK_FATAL", "SR_HEAP_BASE", "SR_HEAP_REUSE_OFF",
            "SR_PARTITION_TOP",     /* another memory layout, or a stop the PSP doesn't have */
        };
        for (size_t i = 0; i < sizeof(k_authentic_drops) / sizeof(k_authentic_drops[0]); i++)
            envp[env_count++] = k_authentic_drops[i];
    }
    /* The relayed runtime writes its boot events to stderr only (#3750); a bare name masks an
       inherited value when the output is not relayed. */
    envp[env_count++] = relay_output && boot_event_path && *boot_event_path
        ? NK_OUTPUT_RELAY_ENV "=" NK_OUTPUT_RELAY_VERSION : NK_OUTPUT_RELAY_ENV;
    /* Code the game installs at run time (#1933): a call into it stops, and the runtime writes a
       capture of it to SR_CODE_CAPTURE. The title's folder is the one `nk_cli.py bringup`
       translates on its next build (cache/bringup/<DISC>/captures under the per-user data
       directory, removed with the title's build cache). The runtime writes into the folder and
       does not create it, so it is created here; a folder that cannot be created is still named,
       and the runtime then names the capture it could not write. A value the user set is kept
       (an empty one turns the capture off). */
    {
        char capture_dir[NK_MAX_PATH];
        char user_capture[8];
        if (nk_platform_env_utf8("SR_CODE_CAPTURE", user_capture, sizeof(user_capture)) == 0 &&
            launch_code_capture_dir(session, capture_dir, sizeof(capture_dir))) {
            int w = snprintf(env_code_capture, sizeof(env_code_capture), "SR_CODE_CAPTURE=%s",
                             capture_dir);
            if (w > 0 && (size_t)w < sizeof(env_code_capture)) {
                (void)nk_platform_mkdir_p_private(capture_dir);
                envp[env_count++] = env_code_capture;
            }
        }
    }
    /* A build can run during play. Only the launcher publishes the file after exit. */
    char env_misses[NK_MAX_PATH + 32] = "SR_MISS_SEEDS";
    session->miss_path[0] = '\0';
    if (session->learn_from_play) {
        unsigned long long id;
        char folder[NK_MAX_PATH], leaf[48];
        PlayRuns runs = {0};
        if (nk_launch_play_folder(session->user_data_root, session->disc_id, folder) &&
            nk_platform_mkdir_p_private(folder) && launch_play_lock(folder, &session->play_lock) &&
            nk_platform_list_files(folder, launch_count_run, &runs) && runs.count < 8 &&
            nk_platform_random_bytes(&id, sizeof(id))) {
            snprintf(leaf, sizeof(leaf), "miss-%016llx.part", id);
            if (launch_join_path(folder, leaf, session->miss_path, sizeof(session->miss_path)))
                snprintf(env_misses, sizeof(env_misses), "SR_MISS_SEEDS=%s", session->miss_path);
        }
        if (!session->miss_path[0]) fprintf(stderr, "Could not start recording code paths.\n");
    }
    envp[env_count++] = env_misses;
    /* Every entry above is one of a fixed set, so this holds by construction; it is checked
       here so a new entry that would overrun the array fails loudly instead. */
    if (env_count >= (int)(sizeof(envp) / sizeof(envp[0]))) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Internal error: the launch environment has too many entries.");
        return NK_ERROR_GENERIC;
    }
    envp[env_count] = NULL;

    /* Build command-line arguments */
    char base_str[32];
    char entry_str[32];
    snprintf(base_str, sizeof(base_str), "0x%x", session->base_address);
    snprintf(entry_str, sizeof(entry_str), "0x%08x", session->entry_point);

    const char *argv[12];
    int argc = 0;
    argv[argc++] = session->executable_path;
    session->argv_has_gui = false;

    if (session->image_path[0]) {
        argv[argc++] = "--image";
        argv[argc++] = session->image_path;
        argv[argc++] = base_str;
        argv[argc++] = entry_str;
        argv[argc++] = "none";
        argv[argc++] = "none";
        if (session->config.gui_mode) {
            argv[argc++] = "--gui";
            session->argv_has_gui = true;
        } else {
            argv[argc++] = "--sched";
        }
    } else {
        if (session->config.gui_mode) {
            argv[argc++] = "--gui";
            session->argv_has_gui = true;
        }
    }
    argv[argc] = NULL;

    /* A session started again after its child ended still holds that child's
       process and job handles (nk_launch_is_running and nk_launch_wait read the
       status but keep them); the spawn below overwrites them, so they are closed
       here first. The live-child case returned above. */
    nk_platform_close_process(&session->process);

    const char *cwd = session->working_directory[0] ? session->working_directory : NULL;
    const char *output = boot_event_path && *boot_event_path ? boot_event_path : NULL;
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (!nk_launch_test_spawn_allowed(session->executable_path)) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "The test's spawn guard refused to start %.*s.",
                 (int)(sizeof(session->last_error) - 64), session->executable_path);
        session->is_running = false;
        return NK_ERROR_PROCESS_SPAWN;
    }
#endif
    NkOutputRelay *relay = NULL;
    if (relay_output && output) {
        /* The launcher writes the file (#3750). One it cannot open fails the start as the
           spawn's own open of it did, without an OS error that would read as a block. */
        relay = launch_relay_create(output, session->last_error, sizeof(session->last_error));
        if (!relay) {
            session->is_running = false;
            return NK_ERROR_PROCESS_SPAWN;
        }
    }
    const NkFileLock *lock = session->shared_stick_lock.held ? &session->shared_stick_lock :
                             session->play_lock.held ? &session->play_lock : NULL;
    bool ok;
    if (relay) {
        ok = nk_platform_spawn_relayed_process(
            session->executable_path, argv, envp, cwd,
            lock, &relay->pipe, &session->process);
    } else {
        ok = lock
            ? nk_platform_spawn_locked_process(session->executable_path, argv, envp, cwd, output,
                                               lock, &session->process)
            : nk_platform_spawn_process(session->executable_path, argv, envp, cwd, output,
                                        &session->process);
    }
    if (ok && relay && !nk_platform_thread_start(&relay->thread, launch_relay_main, relay)) {
        /* Nothing would read the game's output, and its writes would soon block: it is
           stopped, and the start fails by name. */
        nk_platform_terminate_process(&session->process);
        nk_platform_close_process(&session->process);
        launch_relay_free(relay);
        snprintf(session->last_error, sizeof(session->last_error),
                 "The launcher could not start the thread that reads the game's output, so the "
                 "game was stopped.");
        session->is_running = false;
        return NK_ERROR_PROCESS_SPAWN;
    }
    if (!ok && relay) {
        launch_relay_free(relay);
        relay = NULL;
    }
    session->output_relay = relay;

    if (!ok) {
        snprintf(session->last_error, sizeof(session->last_error),
                 "Failed to spawn runtime process (OS error %d): %.*s",
                 session->process.spawn_error, (int)(sizeof(session->last_error) - 60),
                 session->executable_path);
        session->is_running = false;
        return NK_ERROR_PROCESS_SPAWN;
    }

    if (session->package_launch) {
        memcpy(session->package_identity, current.completion_digest,
               sizeof(session->package_identity));
        memcpy(session->runtime_source_commit, current.runtime_source_commit,
               sizeof(session->runtime_source_commit));
        memcpy(session->runtime_source_origin, current.runtime_source_origin,
               sizeof(session->runtime_source_origin));
        memcpy(session->runtime_source_reason, current.runtime_source_reason,
               sizeof(session->runtime_source_reason));
    }
    session->is_running = true;
    return NK_OK;
}

NkResult nk_launch_start(NkLaunchSession *session) {
    if (!session || session->executable_path[0] == '\0') {
        return NK_ERROR_GENERIC;
    }
    if (session->is_running) {
        if (nk_launch_is_running(session)) {
            return NK_ERROR_ALREADY_EXISTS;
        }
    }
    NkResult result = launch_start_child(session);
    /* Every start that did not leave a child running gives the stick back. */
    if (result != NK_OK) launch_stick_give_back(session);
    return result;
}

bool nk_launch_format_input_profile_env(
    const NkLaunchSession *session,
    char *buf,
    size_t buf_sz
) {
    if (!buf || buf_sz == 0) return false;
    buf[0] = '\0';
    if (!session || !session->config.input_profile_path[0]) return false;
    int written = snprintf(buf, buf_sz, "NK_INPUT_PROFILE=%s",
                           session->config.input_profile_path);
    if (written <= 0 || (size_t)written >= buf_sz) {
        buf[0] = '\0';
        return false;
    }
    return true;
}

/* The child is gone: only now may another game or a restore have the stick. */
static void launch_child_ended(NkLaunchSession *session, int exit_code) {
    if (session->miss_path[0] && !launch_publish_run(session->miss_path))
        fprintf(stderr, "Could not save the code path list.\n");
    session->exit_code = exit_code;
    session->is_running = false;
    session->stop_pending = false;
    launch_stick_give_back(session);
}

bool nk_launch_is_running(NkLaunchSession *session) {
    if (!session || !session->is_running) return false;
    bool running = nk_platform_is_process_running(&session->process);
    if (!running) {
        /* The child is gone. Read its status HERE, while the answer still
           exists: on POSIX this poll is what reaped it, so the backend holds
           the status and a later waitpid would only see ECHILD; on Win32 the
           handle is still open. Without this, both polling sequences in
           src/player/main.c called nk_launch_wait on a session this function
           had just marked stopped, which returned the default exit_code and
           reported every runtime exit as 0. */
        launch_child_ended(session, nk_platform_wait_process(&session->process, 0));
    }
    return running;
}

int nk_launch_wait(NkLaunchSession *session, int timeout_ms) {
    return nk_launch_wait_status(session, timeout_ms, NULL);
}

int nk_launch_wait_status(NkLaunchSession *session, int timeout_ms, bool *timed_out) {
    if (timed_out) *timed_out = false;
    if (!session) return -1;
    if (!session->is_running) return session->exit_code;

    int code = nk_platform_wait_process(&session->process, timeout_ms);

    if (timeout_ms >= 0 && code == -1) {
        /* A finite wait that expires returns -1 with the child still alive and
           the handle still valid on both backends. Recording that as the exit
           code and marking the session stopped made a timeout unrecoverable:
           the caller could not wait again, and nk_launch_stop then skipped
           termination and discarded a still-live handle. A child that ended
           with no exit status also reads -1, so only this branch is the
           timeout the caller is told about. */
        if (nk_platform_is_process_running(&session->process)) {
            if (timed_out) *timed_out = true;
            return code;
        }
        /* It exited between the wait expiring and this check, so -1 was the
           timeout rather than the child's status. Ask once more without
           waiting, now that the backend has the answer. */
        code = nk_platform_wait_process(&session->process, 0);
    }

    launch_child_ended(session, code);
    return code;
}

bool nk_launch_stop(NkLaunchSession *session) {
    if (!session) return true;
    if (session->is_running && session->stop_pending) {
        if (nk_launch_is_running(session)) return false;
    } else if (session->is_running) {
        nk_platform_terminate_process(&session->process);
        if (session->process.is_active) {
            /* It may still write its save: keep the handle that follows it and the stick lock. */
            fprintf(stderr, "[LAUNCH] Stop: the game's process %d had not ended after it was "
                            "stopped; it may still be writing\n", session->process.process_id);
            session->stop_pending = true;
            return false;
        }
        launch_child_ended(session, nk_platform_wait_process(&session->process, 0));
    }
    nk_platform_close_process(&session->process);
    launch_stick_give_back(session);
    return true;
}

bool nk_launch_stop_again(NkLaunchSession *session) {
    if (session) session->stop_pending = false;
    return nk_launch_stop(session);
}

static bool launch_run_log_disc_id_ok(const char *disc_id) {
    if (!disc_id) return false;
    size_t len = strlen(disc_id);
    if (len == 0 || len > 32u) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)disc_id[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) return false;
    }
    return true;
}

#if defined(NK_LAUNCH_TEST_SEAMS)
static NkLaunchRunLogCheckpointFn s_run_log_checkpoint = NULL;
static void *s_run_log_checkpoint_ctx = NULL;
static unsigned s_run_log_identity_failures;

void nk_launch_test_set_run_log_checkpoint(NkLaunchRunLogCheckpointFn fn, void *ctx) {
    s_run_log_checkpoint = fn;
    s_run_log_checkpoint_ctx = ctx;
}

void nk_launch_test_fail_run_log_identity_reads(unsigned mask) {
    s_run_log_identity_failures = mask;
}

static void launch_run_log_checkpoint(NkLaunchRunLogPoint point, const char *staged_path) {
    if (s_run_log_checkpoint) s_run_log_checkpoint(point, staged_path, s_run_log_checkpoint_ctx);
}
#define LAUNCH_RUN_LOG_CHECKPOINT(point, staged_path) launch_run_log_checkpoint(point, staged_path)
#else
#define LAUNCH_RUN_LOG_CHECKPOINT(point, staged_path) ((void)0)
#endif

/* The volume and file number of path (nk_platform_file_change_identity); 0 where they
   cannot be read. */
static void launch_run_log_identity(const char *path, uint64_t *volume, uint64_t *file_id) {
    uint64_t changed = 0;
    *volume = 0;
    *file_id = 0;
#if defined(NK_LAUNCH_TEST_SEAMS)
    bool fail_read = (s_run_log_identity_failures & 1u) != 0;
    s_run_log_identity_failures >>= 1;
    if (fail_read) return;
#endif
    nk_platform_file_change_identity(path, &changed, volume, file_id);
}

/* Remove the staging file; one that stays (on Windows, a reader holding it open) is named, and
   the next keep of the same game replaces it. */
static void launch_run_log_drop_part(const char *part) {
    if (nk_remove_utf8(part) != 0 && !nk_platform_path_missing(part)) {
        fprintf(stderr, "[nakagawa] RUN_LOG_PART_LEFT: %.600s could not be removed; the next "
                        "keep of this game replaces it\n", part);
    }
}

/* Finish what a keep that was stopped part way left (a killed player, a power cut): the
   earlier -prev waiting at held goes back, as do the earlier -last when the stop came before
   the new log was published. Called with the game's log lock held, so held is never a live
   run's. False, said on stderr, when a log cannot be put back. */
static bool launch_run_log_recover(const char *last, const char *prev, const char *held) {
    /* Only a name that is not there at all tells of a keep stopped part way. Something at
       -last or -prev that is not a log (a folder) is left as it is, and the publish refuses
       to replace it. */
    bool last_missing = nk_platform_path_missing(last);
    bool prev_missing = nk_platform_path_missing(prev);
    if ((!last_missing && !nk_platform_file_exists(last)) ||
        (!prev_missing && !nk_platform_file_exists(prev))) return true;
    bool ok;
    if (!nk_platform_file_exists(held)) {
        /* Stopped with the only earlier log, -last, at -prev and nothing published; a kept
           -prev otherwise always has a -last beside it. */
        if (!last_missing || prev_missing) return true;
        ok = nk_rename_utf8(prev, last) == 0;
    } else if (prev_missing) {
        /* Stopped before the earlier -last was moved. */
        ok = nk_rename_utf8(held, prev) == 0;
    } else if (last_missing) {
        /* Stopped with the earlier -last at -prev and nothing published. */
        ok = nk_rename_utf8(prev, last) == 0 && nk_rename_utf8(held, prev) == 0;
    } else {
        /* Stopped after publishing: held is the log from before the previous run. */
        ok = nk_remove_utf8(held) == 0;
    }
    if (!ok) {
        fprintf(stderr, "[nakagawa] RUN_LOG_NOT_RESTORED: an earlier keep of this game was "
                        "stopped part way and its logs could not be put back (%.600s, "
                        "%.600s)\n", prev, held);
    }
    return ok;
}

/* The problem marks of a run's cut part (LAUNCH_RUN_LOG_MARK_PREFIX). */
typedef struct {
    uint64_t count;                                     /* all of them; the last ones are kept */
    size_t length[NK_LAUNCH_RUN_LOG_MARKS_MAX];
    char line[NK_LAUNCH_RUN_LOG_MARKS_MAX][160];        /* whole lines, their line end included */
} LaunchRunLogMarks;

/* Read the first `cut` bytes of a run, which end with a whole line, for its mark lines. A line
   too long to be a mark is passed over. False when the run cannot be read. */
static bool launch_run_log_read_marks(FILE *in, uint64_t cut, LaunchRunLogMarks *marks) {
    const size_t prefix = sizeof(LAUNCH_RUN_LOG_MARK_PREFIX) - 1u;
    const size_t line_max = sizeof(marks->line[0]);
    char buffer[16384];
    char line[sizeof(marks->line[0])];
    size_t used = 0; /* of the line read so far; line_max + 1 once it is too long */
    marks->count = 0;
    if (nk_fseek64(in, 0, SEEK_SET) != 0) return false;
    uint64_t offset = 0;
    while (offset < cut) {
        size_t want = cut - offset < sizeof(buffer) ? (size_t)(cut - offset) : sizeof(buffer);
        size_t got = fread(buffer, 1, want, in);
        if (got == 0) return false;
        offset += got;
        if (!buffer[got - 1u]) offset = nk_platform_skip_file_hole(in, offset, cut);
        for (size_t at = 0; at < got;) {
            const char *end = (const char *)memchr(buffer + at, '\n', got - at);
            size_t length = end ? (size_t)(end - (buffer + at)) + 1u : got - at;
            if (used <= line_max && length <= line_max - used && !memchr(buffer + at, 0, length)) {
                memcpy(line + used, buffer + at, length);
                used += length;
            } else {
                used = line_max + 1u;
            }
            at += length;
            if (!end) break;
            if (used <= line_max && used > prefix &&
                memcmp(line, LAUNCH_RUN_LOG_MARK_PREFIX, prefix) == 0) {
                size_t slot = (size_t)(marks->count++ % NK_LAUNCH_RUN_LOG_MARKS_MAX);
                memcpy(marks->line[slot], line, used);
                marks->length[slot] = used;
            }
            used = 0;
        }
    }
    return true;
}

/* Write the marks launch_run_log_read_marks found, oldest first, after a line that counts them. */
static bool launch_run_log_write_marks(FILE *out, const LaunchRunLogMarks *marks) {
    uint64_t kept = marks->count < NK_LAUNCH_RUN_LOG_MARKS_MAX ? marks->count
                                                               : NK_LAUNCH_RUN_LOG_MARKS_MAX;
    if (kept == 0) return true;
    if (fprintf(out, "[nakagawa] problem marks in the cut part: %llu; the last %llu are kept here\n",
                (unsigned long long)marks->count, (unsigned long long)kept) <= 0) return false;
    for (uint64_t i = marks->count - kept; i < marks->count; ++i) {
        size_t slot = (size_t)(i % NK_LAUNCH_RUN_LOG_MARKS_MAX);
        if (fwrite(marks->line[slot], 1, marks->length[slot], out) != marks->length[slot]) return false;
    }
    return true;
}

/* The keep itself, with the game's log lock held. */
static bool launch_run_log_keep_locked(const char *events_path, uint64_t max_bytes,
                                       const char *last, const char *prev, const char *part,
                                       const char *held) {
    if (!launch_run_log_recover(last, prev, held)) return false;

    FILE *in = nk_fopen_utf8(events_path, "rb");
    if (!in) return false;
    int64_t size = -1;
    if (nk_fseek64(in, 0, SEEK_END) == 0) size = nk_ftell64(in);
    LAUNCH_RUN_LOG_CHECKPOINT(NK_LAUNCH_RUN_LOG_MEASURED, part);
    uint64_t cut = size > 0 && (uint64_t)size > max_bytes ? (uint64_t)size - max_bytes : 0;
    if (size < 0 || nk_fseek64(in, (int64_t)cut, SEEK_SET) != 0) {
        fclose(in);
        return false;
    }
    /* A cut run starts at its first whole line, so the kept lines read as the
       runtime wrote them. */
    if (cut > 0) {
        while (cut < (uint64_t)size) {
            int ch = fgetc(in);
            if (ch == EOF) {
                fclose(in);
                return false;
            }
            ++cut;
            if (ch == '\n') break;
            if (!ch && cut % 16384u == 0u)
                cut = nk_platform_skip_file_hole(in, cut, (uint64_t)size);
        }
    }
    /* The pause menu told the player that the problem report lists each mark, so the marks of the
       cut part are kept. */
    LaunchRunLogMarks marks;
    marks.count = 0;
    if (cut > 0 && (!launch_run_log_read_marks(in, cut, &marks) ||
                    nk_fseek64(in, (int64_t)cut, SEEK_SET) != 0)) {
        fclose(in);
        return false;
    }
    /* Only the lock holder writes the staging file (no released build opens this name), so a
       file there is one a stopped keep left; it is replaced, and never kept as a log. */
    FILE *out = nk_fopen_utf8(part, "wb");
    bool ok = out != NULL;
    if (ok && cut > 0) {
        ok = fprintf(out, "[nakagawa] the first %llu bytes of this run were cut; "
                          "the last %llu bytes are kept\n",
                     (unsigned long long)cut, (unsigned long long)((uint64_t)size - cut)) > 0 &&
             launch_run_log_write_marks(out, &marks);
    }
    char buffer[16384];
    uint64_t left = (uint64_t)size - cut;
    while (ok && left) {
        size_t want = left < sizeof(buffer) ? (size_t)left : sizeof(buffer);
        ok = fread(buffer, 1, want, in) == want && fwrite(buffer, 1, want, out) == want;
        left -= want;
    }
    /* A hole or buffered read can hide a truncation. Keep the previous log if the run shrank. */
    if (ferror(in) || nk_fseek64(in, 0, SEEK_END) != 0 || nk_ftell64(in) < size) ok = false;
    fclose(in);
    if (out && fclose(out) != 0) ok = false;
    if (!ok) {
        if (out) launch_run_log_drop_part(part);
        return false;
    }
    /* The staging file this keep wrote, by its volume and file number, read once it is closed
       and again just before the publish. That catches another file put in its place between
       the two; it does not catch the same file rewritten in place, which nothing else does
       while the lock is held. A file number that cannot be read (0) cannot tell, and the log
       is then not published. */
    uint64_t written_volume = 0;
    uint64_t written_id = 0;
    launch_run_log_identity(part, &written_volume, &written_id);

    /* Publish. The earlier -prev is first set aside at held, so that until the staging file
       is -last every step can be undone and a failure leaves both earlier logs under their
       own names (#4450). */
    bool prev_held = false;  /* the earlier -prev is at held */
    bool last_moved = false; /* the earlier -last is at prev */
    if (nk_platform_file_exists(last)) {
        if (nk_platform_file_exists(prev)) {
            prev_held = nk_rename_utf8(prev, held) == 0;
            ok = prev_held;
        }
        if (ok) {
            last_moved = nk_rename_utf8(last, prev) == 0;
            ok = last_moved;
        }
    }
    bool stage_ours = true;
    if (ok) LAUNCH_RUN_LOG_CHECKPOINT(NK_LAUNCH_RUN_LOG_PUBLISHING, part);
    if (ok) {
        uint64_t staged_volume = 0;
        uint64_t staged_id = 0;
        launch_run_log_identity(part, &staged_volume, &staged_id);
        if (written_id == 0 || staged_id == 0) {
            fprintf(stderr, "[nakagawa] RUN_LOG_STAGE_UNKNOWN: cannot tell whether %.600s is "
                            "the file this keep wrote; it is not kept\n", part);
            ok = false;
        } else if (staged_volume != written_volume || staged_id != written_id) {
            fprintf(stderr, "[nakagawa] RUN_LOG_STAGE_REPLACED: %.600s is not the file this "
                            "keep wrote; it is not kept\n", part);
            stage_ours = false;
            ok = false;
        }
    }
    if (ok && nk_rename_utf8(part, last) != 0) ok = false;
    if (!ok) {
        if (stage_ours) launch_run_log_drop_part(part);
        /* Put the earlier logs back, -last first; -prev is put back only once it no longer
           holds the earlier -last. */
        bool last_back = !last_moved || nk_rename_utf8(prev, last) == 0;
        bool prev_back = last_back && (!prev_held || nk_rename_utf8(held, prev) == 0);
        if (!last_back) {
            fprintf(stderr, "[nakagawa] RUN_LOG_NOT_RESTORED: the earlier -last log could not "
                            "be put back and is at %.600s\n", prev);
        }
        if (prev_held && !prev_back) {
            fprintf(stderr, "[nakagawa] RUN_LOG_NOT_RESTORED: the earlier -prev log could not "
                            "be put back and is at %.600s\n", held);
        }
        return false;
    }
    if (prev_held && nk_remove_utf8(held) != 0) {
        /* The new log is kept; the log from before the previous run stays at held, which no
           reader takes for a kept log, until the next keep of this game removes it. */
        fprintf(stderr, "[nakagawa] RUN_LOG_OLDEST_LEFT: %.600s could not be removed\n", held);
    }
    return true;
}

bool nk_launch_keep_run_log_in(const char *events_path, const char *log_dir,
                               const char *disc_id, uint64_t max_bytes,
                               char *out_path, size_t out_size) {
    if (out_path && out_size) out_path[0] = '\0';
    if (!events_path || !events_path[0] || !log_dir || !log_dir[0] ||
        !launch_run_log_disc_id_ok(disc_id) || max_bytes == 0 ||
        !out_path || out_size == 0) return false;

    /* The staging, set-aside and lock names are the kept names and five bytes, as the one
       staging name, -last.txt.part, was before them, so every log folder that fitted still
       fits. Builds before #4450 write -last.txt.part and know no lock; staging under
       another name keeps their bytes out of what this keep publishes. */
    char last[NK_MAX_PATH];
    char prev[NK_MAX_PATH];
    char part[NK_MAX_PATH];
    char held[NK_MAX_PATH];
    char lock_path[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    int w_last = snprintf(last, sizeof(last), "%s%cgame-%s-last.txt", log_dir, sep, disc_id);
    int w_prev = snprintf(prev, sizeof(prev), "%s%cgame-%s-prev.txt", log_dir, sep, disc_id);
    if (w_last <= 0 || (size_t)w_last >= sizeof(last) || (size_t)w_last >= out_size ||
        w_prev <= 0 || (size_t)w_prev >= sizeof(prev)) return false;
    int w_part = snprintf(part, sizeof(part), "%s.next", last);
    int w_held = snprintf(held, sizeof(held), "%s.held", prev);
    int w_lock = snprintf(lock_path, sizeof(lock_path), "%s.lock", last);
    if (w_part <= 0 || (size_t)w_part >= sizeof(part) ||
        w_held <= 0 || (size_t)w_held >= sizeof(held) ||
        w_lock <= 0 || (size_t)w_lock >= sizeof(lock_path)) return false;
    LAUNCH_RUN_LOG_CHECKPOINT(NK_LAUNCH_RUN_LOG_NAMED, part);
    if (!nk_platform_mkdir_p(log_dir)) return false;

    /* One keep of a game's logs at a time, across processes: two runs that end together
       never move each other's logs, and each success is a log that is kept. The lock is
       tried once and never waited for, since the launcher's window thread calls this: a
       keep that finds it taken fails at once and its caller keeps the run's output. The
       OS lock goes with a holder that is killed, and the next keep finishes what it left.
       A file system call that stalls (a network share) is not bounded here. */
    NkFileLock lock;
    if (!nk_platform_file_lock_acquire(&lock, lock_path, 0u)) {
        fprintf(stderr, "[nakagawa] RUN_LOG_BUSY: %.600s was not kept: %s\n", last,
                lock.failure == NK_FILE_LOCK_HELD
                    ? "another run of this game was keeping its log"
                    : "its lock file could not be used");
        return false;
    }
    bool kept = launch_run_log_keep_locked(events_path, max_bytes, last, prev, part, held);
    nk_platform_file_lock_release(&lock);
    if (!kept) return false;
    snprintf(out_path, out_size, "%s", last);
    return true;
}

bool nk_launch_keep_run_log(const char *events_path, const char *disc_id,
                            char *out_path, size_t out_size) {
    char log_dir[NK_MAX_PATH];
    if (out_path && out_size) out_path[0] = '\0';
    if (!nk_platform_get_path(NK_PATH_LOGS, log_dir, sizeof(log_dir))) return false;
    return nk_launch_keep_run_log_in(events_path, log_dir, disc_id,
                                     NK_LAUNCH_RUN_LOG_MAX_BYTES, out_path, out_size);
}

bool nk_launch_describe_spawn_block(int os_error, const char *program,
                                    const char *program_title,
                                    const char *program_path,
                                    NkSpawnBlockReport *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    NkSpawnBlock block = nk_platform_spawn_block(os_error);
    if (block == NK_SPAWN_BLOCK_NONE) return false;
    if (!program || !program[0]) program = "the program";
    if (!program_title || !program_title[0]) program_title = "program";
    out->block = block;
    switch (block) {
        case NK_SPAWN_BLOCK_ACCESS_DENIED:
            snprintf(out->code, sizeof(out->code), "WINDOWS_BLOCKED_START");
            snprintf(out->title, sizeof(out->title), "Windows blocked the %s", program_title);
            snprintf(out->message, sizeof(out->message),
                     "Windows refused to start %s (access denied). This is often a Microsoft "
                     "Defender attack surface reduction rule, which blocks programs new to "
                     "Windows; Nakagawa builds each game on this device from your own disc, so each "
                     "is new. Protection history in Windows Security names the rule. Check your "
                     "Nakagawa download against the SHA-256 on its release page and rebuild the "
                     "game's package. If it happens again, report it on Nakagawa's issue "
                     "tracker. Don't turn Windows Security off.",
                     program);
            break;
        case NK_SPAWN_BLOCK_THREAT:
            snprintf(out->code, sizeof(out->code), "WINDOWS_DEFENDER_THREAT");
            snprintf(out->title, sizeof(out->title), "Windows Security blocked the %s",
                     program_title);
            snprintf(out->message, sizeof(out->message),
                     "Windows Security says %s contains a threat, so Windows would not start it. "
                     "Protection history in Windows Security names the detection. Nakagawa "
                     "builds each game on this device from your own disc. Check your Nakagawa "
                     "download against the SHA-256 on its release page and rebuild the game's "
                     "package. If it is still flagged, report a possible false positive on "
                     "Nakagawa's issue tracker and to Microsoft. Don't turn Windows Security off.",
                     program);
            break;
        case NK_SPAWN_BLOCK_POLICY:
        default:
            snprintf(out->code, sizeof(out->code), "WINDOWS_POLICY_BLOCKED");
            snprintf(out->title, sizeof(out->title), "Windows blocked the %s", program_title);
            snprintf(out->message, sizeof(out->message),
                     "A Windows policy on this device does not allow %s to start. Whoever manages "
                     "this device sets that policy (AppLocker, App Control or a software restriction "
                     "policy), and only they can change it. Show them this message and its "
                     "details. Don't turn Windows Security off.",
                     program);
            break;
    }
    char os_text[256];
    if (!nk_platform_describe_os_error(os_error, os_text, sizeof(os_text))) os_text[0] = '\0';
    snprintf(out->details, sizeof(out->details), "Windows error %d%s%.200s\nProgram: %.240s",
             os_error, os_text[0] ? ": " : "", os_text,
             program_path && program_path[0] ? program_path : "(unknown)");
    return true;
}
