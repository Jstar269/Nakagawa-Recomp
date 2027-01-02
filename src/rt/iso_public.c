// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <limits.h>

#include "iso.h"
#include "perf.h"

#define NK_ISO_NO_PLAYER_EXTRAS 1
#include "../core/nk_iso.c"
#define NK_DISC_HASH_ONLY
#include "../core/nk_disc_verify.c"
#undef NK_DISC_HASH_ONLY

#define ISO_PUBLIC_IMPL 1
#include "iso_internal.h"

#if defined(_WIN32) || defined(_WIN64)
static SRWLOCK s_iso_lock = SRWLOCK_INIT;
void iso_lock(void) { AcquireSRWLockExclusive(&s_iso_lock); }
void iso_unlock(void) { ReleaseSRWLockExclusive(&s_iso_lock); }
#else
#include <pthread.h>
static pthread_mutex_t s_iso_lock = PTHREAD_MUTEX_INITIALIZER;
void iso_lock(void) { pthread_mutex_lock(&s_iso_lock); }
void iso_unlock(void) { pthread_mutex_unlock(&s_iso_lock); }
#endif

uint16_t iso_volume_sequence(const uint8_t *p) { return nk_iso_volume_sequence(p); }
bool iso_refuse(const char *reason) { return nk_iso_refuse(reason); }
bool iso_span(const NkIsoReader *reader, NkIsoExtent extent) {
    const uint64_t start = (uint64_t)extent.lba * SECTOR_SIZE, end = iso_mods_end(reader->file_size);
    return nk_iso_span(reader, extent) || (iso_mods_active && start <= end && extent.size <= end - start);
}
bool iso_joliet_name(const uint8_t *p, size_t bytes, char *out, size_t cap) {
    return nk_iso_joliet_name(p, bytes, out, cap);
}
NkResult iso_read_directory(NkIsoReader *reader, uint32_t dir_lba, uint32_t dir_size,
                            uint8_t **out_buf) {
    const NkResult result = nk_iso_read_directory(reader, dir_lba, dir_size, out_buf);
    if (result == NK_OK && iso_mods_active) iso_mods_patch((uint64_t)dir_lba * SECTOR_SIZE, *out_buf, dir_size);
    return result;
}

/* The longest PSP_ISO path the reader takes, terminator included. The launcher's own paths
 * are far shorter (NK_MAX_PATH); a longer one is refused by name, never truncated. */
#define ISO_PATH_CAP 1024u

NkIsoReader *s_reader = NULL;
static char s_current_iso_path[ISO_PATH_CAP] = {0};

/* The folders read last, so a lookup reads the disc only for a folder it has not seen lately
 * (#5928). Bounded by their number and by the entries in all of them (an entry is under 1 KiB); the
 * folder used longest ago goes first, and all of them go with the image. */
#define ISO_KEPT_FOLDERS 32u
#define ISO_KEPT_ENTRIES 16384u
typedef struct {
    IsoDirectory dir;
    char path[512];
    uint64_t used; /* s_folder_clock at the last use; 0 = free */
} IsoFolder;
static IsoFolder s_folders[ISO_KEPT_FOLDERS];
static uint64_t s_folder_clock;
static IsoFolder *s_folder; /* the folder iso_directory gave last, or NULL */
static NkIsoExtent s_joliet;
static int s_susp_skip = -1;

static void iso_dir_free(IsoDirectory *dir) {
    for (size_t i = 0; i < dir->count; i++) free(dir->members[i].sections);
    free(dir->members);
    *dir = (IsoDirectory){0};
}

static void iso_folder_free(IsoFolder *folder) {
    if (folder == s_folder) s_folder = NULL;
    iso_dir_free(&folder->dir);
    folder->path[0] = '\0';
    folder->used = 0;
}

/* A free place for a folder of `entries` entries, made by letting go of the folders used longest
 * ago. A folder over the bound by itself is kept alone. */
static IsoFolder *iso_folder_place(size_t entries) {
    for (;;) {
        IsoFolder *place = NULL, *oldest = NULL;
        size_t kept = 0;
        for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) {
            IsoFolder *f = &s_folders[i];
            if (!f->used) place = f;
            else if (!oldest || f->used < oldest->used) oldest = f;
            kept += f->dir.count;
        }
        if (!oldest || (place && kept + entries <= ISO_KEPT_ENTRIES)) return place;
        iso_folder_free(oldest);
    }
}

IsoMember *iso_append(IsoDirectory *dir) {
    if (dir->count == dir->capacity) {
        if (dir->capacity >= SIZE_MAX / sizeof(IsoMember) / 2) return NULL;
        size_t capacity = dir->capacity ? dir->capacity * 2 : 16;
        IsoMember *grown = realloc(dir->members, capacity * sizeof(IsoMember));
        if (!grown) return NULL;
        dir->capacity = capacity;
        dir->members = grown;
    }
    IsoMember *m = &dir->members[dir->count++];
    memset(m, 0, sizeof(*m));
    return m;
}

static IsoMap *s_maps;
static size_t s_map_count;
static IsoOverlay s_overlay;   /* iso_set_overlay, under the lock */

void iso_forget_folders(void) {
    for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) iso_folder_free(&s_folders[i]);
}

/* Owned by the mounted reader, under the same lock as reads and remounts. */
static struct {
    NkSha1 sha;
    uint32_t crc;
    uint64_t offset;
    int status;
    uint8_t digest[32];
} s_image_hash;

static void iso_clear_image(void) {
    memset(&s_image_hash, 0, sizeof s_image_hash);
    if (s_overlay) {
        /* Its positions belong to the image that is going away. */
        fprintf(stderr, "ISO_OVERLAY_DROPPED: the disc image changed, so its file patches are off\n");
        s_overlay = NULL;
    }
    iso_mods_clear();
    iso_forget_folders();
    s_joliet = (NkIsoExtent){0};
    s_susp_skip = -1;
    for (size_t i = 0; i < s_map_count; i++) free(s_maps[i].sections);
    free(s_maps);
    s_maps = NULL;
    s_map_count = 0;
}

/* Tokens descend from UINT32_MAX, strictly above every physical LBA,
 * including a partial last sector and the LBA of a zero-length file. */
static bool iso_token(const IsoMember *member, uint32_t *out) {
    if (!member->count) {
        *out = member->info.lba;
        return true;
    }
    for (size_t i = 0; i < s_map_count; i++) {
        if (s_maps[i].count == member->count &&
            !memcmp(s_maps[i].sections, member->sections, member->count * sizeof(NkIsoExtent))) {
            *out = UINT32_MAX - (uint32_t)i;
            return true;
        }
    }
    if (s_map_count >= SIZE_MAX / sizeof(IsoMap) || s_map_count >= UINT32_MAX ||
        UINT32_MAX - s_map_count <= iso_mods_end(s_reader->file_size) / SECTOR_SIZE)
        return nk_iso_refuse("ISO_TOKEN_RANGE");
    IsoMap *maps = realloc(s_maps, (s_map_count + 1) * sizeof(IsoMap));
    if (!maps) return nk_iso_refuse("ISO_NO_MEMORY");
    s_maps = maps;
    IsoMap *map = &maps[s_map_count];
    size_t bytes = member->count * sizeof(NkIsoExtent);
    map->sections = malloc(bytes);
    if (!map->sections) return nk_iso_refuse("ISO_NO_MEMORY");
    memcpy(map->sections, member->sections, bytes);
    map->count = member->count;
    map->size = member->info.size;
    *out = UINT32_MAX - (uint32_t)s_map_count++;
    return true;
}

const IsoMap *iso_map(uint32_t token) {
    size_t index = UINT32_MAX - token;
    return index < s_map_count ? &s_maps[index] : NULL;
}

/* A read of the disc's sectors: the image's own, or with mods the rebuilt disc's, with the overlay's
 * bytes laid over it. */
static int iso_read_sectors(uint32_t lba, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    const int got = iso_mods_active ? iso_mods_read(lba, offset, dst, bytes)
                                    : nk_iso_reader_read(s_reader, lba, offset, dst, bytes);
    if (got > 0 && s_overlay) s_overlay((uint64_t)lba * SECTOR_SIZE + offset, dst, (uint32_t)got);
    return got;
}

static int iso_read_map(const IsoMap *map, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    if (offset >= map->size) return 0;
    if (bytes > map->size - offset) bytes = map->size - offset;
    uint32_t done = 0;
    for (size_t i = 0; i < map->count && done < bytes; i++) {
        NkIsoExtent part = map->sections[i];
        if (offset >= part.size) {
            offset -= part.size;
            continue;
        }
        uint32_t n = part.size - offset;
        if (n > bytes - done) n = bytes - done;
        int got = iso_read_sectors(part.lba, offset, dst + done, n);
        if (got < 0) return -1;
        done += (uint32_t)got;
        if ((uint32_t)got < n) break;
        offset = 0;
    }
    return (int)done;
}

/* The devices that name the disc: disc0:, umd0:, umd1: and umd: (any case, as the HLE's device
 * checks read them). A name on any other device (ms0:, host0:, flash0:, ...) is never a disc
 * file, even when the rest of it matches one. */
static int iso_disc_device(const char *path, size_t prefix_len) {
    static const char *const devices[] = {"disc0", "umd0", "umd1", "umd"};
    for (size_t d = 0; d < sizeof(devices) / sizeof(devices[0]); d++) {
        size_t n = strlen(devices[d]);
        if (n != prefix_len) continue;
        size_t i = 0;
        while (i < n && tolower((unsigned char)path[i]) == devices[d][i]) i++;
        if (i == n) return 1;
    }
    return 0;
}

static const char *iso_normalize_path(const char *guest_path, char *buf, size_t buf_sz) {
    if (!guest_path || !buf || buf_sz == 0) return NULL;
    const char *p = guest_path;
    const char *colon = strchr(p, ':');
    if (colon) {
        if (!iso_disc_device(guest_path, (size_t)(colon - guest_path))) return NULL;
        p = colon + 1;
    }
    for (;;) {
        while (*p == '/' || *p == '\\') p++;
        if (p[0] == '.' && (p[1] == '/' || p[1] == '\\')) {
            p += 2;
            continue;
        }
        break;
    }
    size_t len = strlen(p);
    if (len >= buf_sz) return NULL;
    memcpy(buf, p, len + 1);
    while (len > 0 && (buf[len - 1] == '/' || buf[len - 1] == '\\')) {
        buf[--len] = '\0';
    }
    return buf;
}

static void iso_path_too_long(size_t bytes) {
    static int reported = 0;
    if (reported) return;
    reported = 1;
    fprintf(stderr,
            "ISO_PATH_TOO_LONG: PSP_ISO is %zu bytes as UTF-8; the ISO reader takes at most %u, "
            "so no disc image is opened\n",
            bytes, (unsigned)(ISO_PATH_CAP - 1u));
}

/* A PSP_ISO that names a Windows device (\\.\, \??\, a reserved name such as NUL or COM1) is
 * never opened (#3337); nk_iso_reader_open refuses it too. Said once, by name. */
static void iso_path_is_device(void) {
    static int reported = 0;
    if (reported) return;
    reported = 1;
    fprintf(stderr,
            "DISC_PATH_IS_DEVICE: PSP_ISO names a Windows device, not a disc image file, "
            "so no disc image is opened\n");
}

/* PSP_ISO as UTF-8, or NULL when it is unset, empty or longer than the reader takes. */
static const char *get_iso_env(void) {
#if defined(_WIN32) || defined(_WIN64)
    /* nk_iso opens paths as UTF-8 (_wfopen). getenv() returns the ANSI code page,
     * which mangles names such as "Hot Shots Tennis - Get a Grip™ [...].iso", so
     * read the variable as UTF-16 and convert. */
    static char utf8_env[ISO_PATH_CAP];
    const wchar_t *w = _wgetenv(L"PSP_ISO");
    if (!w || !w[0]) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    if ((size_t)need > sizeof(utf8_env)) {
        iso_path_too_long((size_t)need - 1u);
        return NULL;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, utf8_env, (int)sizeof(utf8_env), NULL, NULL);
    return n > 0 ? utf8_env : NULL;
#else
    const char *env = getenv("PSP_ISO");
    if (!env || !env[0]) return NULL;
    size_t len = strlen(env);
    if (len >= ISO_PATH_CAP) {
        iso_path_too_long(len);
        return NULL;
    }
    return env;
#endif
}

/* Opens the image PSP_ISO names, reading the variable afresh: iso_init() and the first use. */
static int iso_init_locked(void) {
    const char *iso_env = get_iso_env();
    if (s_reader) {
        if (iso_env && strcmp(s_current_iso_path, iso_env) == 0) {
            return 0;
        }
        /* A re-init with PSP_ISO changed or unset no longer reads the old image. */
        nk_iso_reader_close(s_reader);
        s_reader = NULL;
        s_current_iso_path[0] = '\0';
        iso_clear_image();
    }
    if (!iso_env) {
        return -1;
    }
    if (nk_shared_path_is_device(iso_env)) {
        iso_path_is_device();
        return -1;
    }
    s_reader = nk_iso_reader_open(iso_env);
    if (!s_reader) {
        fprintf(stderr, "ISO_OPEN_FAILED: cannot open and validate the primary volume\n");
        return -1;
    }
    if (!nk_iso_joliet_root(s_reader, &s_joliet)) {
        nk_iso_reader_close(s_reader);
        s_reader = NULL;
        iso_clear_image();
        return -1;
    }
    strncpy(s_current_iso_path, iso_env, sizeof(s_current_iso_path) - 1);
    s_current_iso_path[sizeof(s_current_iso_path) - 1] = '\0';
    iso_mods_load();
    return 0;
}

/* Every read, lookup and listing comes through here. An open reader is kept: PSP_ISO does not
 * change during a run, so it is read again only by iso_init() or while no image is open. */
static int ensure_reader_locked(void) {
    if (s_reader) {
        return 0;
    }
    return iso_init_locked();
}

static int iso_verified_digest(void) {
    const char *known = getenv("SR_DISC_DIGEST");
    char stamp[65];
    if (!known || strlen(known) != 112 || strspn(known, "0123456789abcdef") != 112 ||
        !nk_shared_file_stamp(s_reader->f, stamp) || strncmp(known, stamp, 64)) return 0;
    for (unsigned i = 0; i < 24; i++) {
        char pair[3] = {known[64 + 2*i], known[65 + 2*i], 0};
        s_image_hash.digest[i] = (uint8_t)strtoul(pair, NULL, 16);
    }
    return 1;
}

int iso_digest(enum IsoDigestMode mode, uint8_t out[32]) {
    ISO_LOCK();
    if (!s_reader) {
        const char *path = getenv("PSP_ISO");
        if (!path || !*path) {
            if (out) memset(out, 0, 32);
            ISO_UNLOCK();
            return 1;
        }
        if (ensure_reader_locked() != 0) {
            ISO_UNLOCK();
            return -1;
        }
    }
    const uint64_t size = nk_iso_reader_file_size(s_reader);
    if (!s_image_hash.offset && !s_image_hash.status && iso_verified_digest()) s_image_hash.status = 1;
    while (!s_image_hash.status && mode != ISO_CACHED) {
        static uint8_t chunk[128 * 1024];
        uint64_t left = size - s_image_hash.offset;
        uint32_t n = left > sizeof chunk ? sizeof chunk : (uint32_t)left;
        if (nk_iso_reader_read(s_reader, 0, s_image_hash.offset, chunk, n) != (int)n) {
            s_image_hash.status = -1;
            break;
        }
        if (!s_image_hash.offset) nk_sha1_init(&s_image_hash.sha);
        nk_sha1_update(&s_image_hash.sha, chunk, n);
        s_image_hash.crc = nk_crc32_update(s_image_hash.crc, chunk, n);
        s_image_hash.offset += n;
        if (s_image_hash.offset == size) {
            nk_sha1_finish(&s_image_hash.sha, s_image_hash.digest);
            for (unsigned i = 0; i < 4; i++)
                s_image_hash.digest[23-i] = (uint8_t)(s_image_hash.crc >> (8*i));
            s_image_hash.status = 1;
        }
        if (mode == ISO_STEP) break;
    }
    int status = s_image_hash.status;
    if (status == 1 && out) {
        memcpy(out, s_image_hash.digest, 24);
        memcpy(out + 24, &size, 8);
    }
    ISO_UNLOCK();
    return status;
}

int iso_init(void) {
    ISO_LOCK();
    int rc = iso_init_locked();
    ISO_UNLOCK();
    return rc;
}

/* A title reads a UMD file by its start sector. sceIoGetstat reports the file's starting
 * LBN in st_private[0], and the title opens the raw extent it names as
 * "sce_lbn0x<LBN>_size0x<SIZE>": LBN in hexadecimal 2048-byte sectors and SIZE in
 * hexadecimal bytes. Either "0x" may be left out ("sce_lbn<LBN>_size<SIZE>", the other
 * common spelling; behaviour reference: PPSSPP Core/FileSystems/ISOFileSystem.cpp parseLBN),
 * and a title does write that form. The name is the extent itself, not a directory entry, so
 * it resolves without a directory lookup, but only while an image is open. Only a name of
 * exactly that form is an extent. */
static int iso_hex_field(const char *p, size_t max_digits, const char **end, uint32_t *out) {
    uint32_t value = 0;
    size_t n = 0;
    for (;; p++, n++) {
        int c = (unsigned char)*p, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (n >= max_digits) return 0;
        value = (value << 4) | (uint32_t)d;
    }
    if (n == 0) return 0;
    *end = p;
    *out = value;
    return 1;
}

static const char *iso_skip_hex_prefix(const char *p) {
    return p[0] == '0' && p[1] == 'x' ? p + 2 : p;
}

static int iso_parse_sector_extent(const char *path, uint32_t *out_lba, uint32_t *out_size) {
    static const char lbn_tag[] = "sce_lbn";
    static const char size_tag[] = "_size";
    const size_t lbn_len = sizeof(lbn_tag) - 1u;
    const size_t size_len = sizeof(size_tag) - 1u;
    if (strncmp(path, lbn_tag, lbn_len) != 0) return 0;
    const char *lbn_end = NULL, *size_end = NULL;
    uint32_t lba = 0, size = 0;
    if (!iso_hex_field(iso_skip_hex_prefix(path + lbn_len), 8u, &lbn_end, &lba)) return 0;
    if (strncmp(lbn_end, size_tag, size_len) != 0) return 0;
    if (!iso_hex_field(iso_skip_hex_prefix(lbn_end + size_len), 8u, &size_end, &size)) return 0;
    if (*size_end != '\0' || size == 0u) return 0;
    *out_lba = lba;
    *out_size = size;
    return 1;
}

int iso_sector_extent_path(const char *guest_path, char *out, size_t out_size) {
    char norm_path[512];
    uint32_t lba = 0, size = 0;
    if (!guest_path || !out ||
        (strncmp(guest_path, "disc0:", 6) != 0 && strncmp(guest_path, "umd0:", 5) != 0) ||
        !iso_normalize_path(guest_path, norm_path, sizeof(norm_path)) ||
        !iso_parse_sector_extent(norm_path, &lba, &size)) {
        return 0;
    }
    int written = snprintf(out, out_size, "disc0:/sce_lbn0x%x_size0x%x", (unsigned)lba, (unsigned)size);
    return written > 0 && (size_t)written < out_size;
}

bool iso_system_use(const uint8_t *r, bool root_dot, bool dot, NkIsoRockRidge *rr) {
    unsigned used = 33u + r[32] + !(r[32] & 1);
    if (used > r[0]) return s_susp_skip < 0 || nk_iso_refuse("ISO_MALFORMED_SUSP");
    unsigned size = r[0] - used;
    const uint8_t *p = r + used;
    /* Only SP on the primary root's self record opts in. CD-ROM XA may
     * precede it with its 14-byte system use record. */
    if (root_dot) {
        unsigned off = 0;
        if (!nk_iso_susp_indicator(p, size)) {
            if (size < 14 || !nk_iso_susp_indicator(p + 14, size - 14)) return true;
            off = 14;
            if (p[off + 6] != off) return nk_iso_refuse("ISO_MALFORMED_SUSP");
        }
        s_susp_skip = p[off + 6];
        return nk_iso_susp(s_reader, p + off, size - off, true, rr);
    }
    if (s_susp_skip < 0 || !size) return true;
    if (size < (unsigned)s_susp_skip) return nk_iso_refuse("ISO_MALFORMED_SUSP");
    return nk_iso_susp(s_reader, p + s_susp_skip, size - s_susp_skip, dot, rr);
}

/* The caller has checked the section (iso_record_damage). False only without memory. */
bool iso_add_section(IsoMember *m, NkIsoExtent part, bool more) {
    if (more || m->count) {
        if (m->count == m->capacity) {
            if (m->capacity > SIZE_MAX / sizeof(part) / 2) return nk_iso_refuse("ISO_MULTI_EXTENT");
            size_t capacity = m->capacity ? m->capacity * 2 : 2;
            NkIsoExtent *parts = realloc(m->sections, capacity * sizeof(part));
            if (!parts) return nk_iso_refuse("ISO_NO_MEMORY");
            m->sections = parts;
            m->capacity = capacity;
        }
        m->sections[m->count++] = part;
    }
    m->info.size += part.size;
    return true;
}

void iso_primary_name(const char *original, char *out) {
    size_t n = strcspn(original, ";");
    if (n && original[n - 1] == '.') n--;
    memcpy(out, original, n);
    out[n] = '\0';
}

bool iso_same_name(const char *a, const char *b) { return strcasecmp(a, b) == 0; }

static bool iso_primary_matches(const IsoMember *m, const char *name) {
    return !m->supplementary &&
           nk_iso_name_matches(name, (const uint8_t *)m->original, (uint8_t)strlen(m->original));
}

static bool iso_alternate_matches(const IsoMember *m, const char *name) {
    if (m->rr_name && !strcasecmp(name, m->info.name)) return true;
    const char *joliet = m->supplementary ? m->info.name : m->alternate;
    return *joliet && nk_iso_name_matches(name, (const uint8_t *)joliet, (uint8_t)strlen(joliet));
}

static bool iso_same_file(const IsoMember *a, const IsoMember *b) {
    return !a->info.is_dir && !b->info.is_dir && a->info.size &&
           a->info.lba == b->info.lba && a->info.size == b->info.size && a->count == b->count &&
           (!a->count || !memcmp(a->sections, b->sections, a->count * sizeof(NkIsoExtent)));
}

static void iso_plain_names_only(const char *reason, const char *path) {
    fprintf(stderr, "%s: disc folder '%s': its list of long file names is damaged; its plain names are used\n",
            reason, path);
}

/* Never pair directory records by position. Same-name directories can
 * have different sectors. Only a unique, identical file map establishes
 * an alternate spelling. Primary and NM names always remain searchable. */
static bool iso_merge_joliet(IsoDirectory *dir, IsoDirectory *extra) {
    size_t primary = dir->count;
    for (size_t i = 0; i < extra->count; i++) {
        IsoMember *j = &extra->members[i];
        if (j->damage) continue;
        IsoMember *match = NULL;
        size_t same = 0;
        bool taken = false;
        for (size_t k = 0; k < dir->count; k++) {
            IsoMember *p = &dir->members[k];
            if (iso_primary_matches(p, j->info.name) || iso_alternate_matches(p, j->info.name)) {
                if (p->info.is_dir && j->info.is_dir && !p->joliet_child.size)
                    p->joliet_child = j->joliet_child;
                if (k < primary && !p->info.is_dir && !j->info.is_dir && p->info.lba == j->info.lba &&
                    p->info.size == j->info.size)
                    p->joliet_record = j->record;
                taken = true;
                break;
            }
            if (k < primary && !p->damage && (iso_same_file(p, j) || iso_mods_one_file(p->record, j->record))) {
                match = p;
                same++;
            }
        }
        if (taken) continue;
        if (same == 1 && !match->alternate[0]) {
            char *name = match->info.name;
            /* A case-only change already matched above. Keep ordinary primary
             * names unless the primary lost length or substituted characters. */
            bool shortened = strlen(name) < strlen(j->info.name) || strpbrk(name, "_~");
            memcpy(match->alternate, j->info.name, sizeof(match->alternate));
            match->joliet_record = j->record;
            if (!match->rr_name && shortened) memcpy(name, j->info.name, sizeof(match->info.name));
        } else {
            IsoMember *entry = iso_append(dir);
            if (!entry) return nk_iso_refuse("ISO_NO_MEMORY");
            *entry = *j;
            j->sections = NULL;
        }
    }
    return true;
}

/* The long names of the folder at `path`. They only add to the plain list, so a damaged list of
 * them is left out whole and the plain names stand (#5901). It still refuses a folder that only
 * the long names have, and one that can't be read or held now: neither is damage. */
static bool iso_load_long_names(IsoDirectory *extra, NkIsoExtent primary, NkIsoExtent joliet,
                                const char *path) {
    if (iso_load_tree(extra, joliet, true, path)) return true;
    if (!extra->malformed || !primary.size) return false;
    iso_dir_free(extra);
    iso_plain_names_only("ISO_MALFORMED_DIRECTORY", path);
    return true;
}

/* Make the folder at `path` the current one (s_folder), read from the disc or kept from an
 * earlier lookup. A folder that can't be read is not kept. */
static bool iso_directory(const char *path, NkIsoExtent primary, NkIsoExtent joliet) {
    for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) {
        if (s_folders[i].used && !strcmp(path, s_folders[i].path)) {
            s_folder = &s_folders[i];
            s_folder->used = ++s_folder_clock;
            return true;
        }
    }
    IsoDirectory dir = {0}, extra = {0};
    bool ok = iso_load_tree(&dir, primary, false, path) &&
              iso_load_long_names(&extra, primary, joliet, path) && iso_merge_joliet(&dir, &extra);
    iso_dir_free(&extra);
    if (!ok) {
        iso_dir_free(&dir);
        return false;
    }
    static bool reported;
    if (!reported && (joliet.size || s_susp_skip >= 0)) {
        fprintf(stderr, "ISO_EXTENSIONS: Experimental directory traversal (PPSSPP-derived, not PSP-measured)\n");
        reported = true;
    }
    /* Keep only what is in use, so that ISO_KEPT_ENTRIES bounds the memory too. */
    IsoMember *fitted = dir.count ? realloc(dir.members, dir.count * sizeof(IsoMember)) : NULL;
    if (fitted) {
        dir.members = fitted;
        dir.capacity = dir.count;
    }
    s_folder = iso_folder_place(dir.count);
    s_folder->dir = dir;
    memcpy(s_folder->path, path, strlen(path) + 1);
    s_folder->used = ++s_folder_clock;
    return true;
}

/* Primary identifiers win in either record order. Listing must use the
 * same rule before offering an alternate spelling to the caller. */
static IsoMember *iso_find_member(const char *name) {
    IsoMember *alternate = NULL;
    for (size_t i = 0; i < s_folder->dir.count; i++) {
        IsoMember *m = &s_folder->dir.members[i];
        if (iso_primary_matches(m, name)) return m;
        if (!alternate && iso_alternate_matches(m, name)) alternate = m;
    }
    return alternate;
}

static bool iso_same_folder(NkIsoExtent a, NkIsoExtent b) { return a.size && b.size && a.lba == b.lba; }

static int iso_resolve_refused(const char *reason) {
    (void)nk_iso_refuse(reason);
    return ISO_LOOKUP_FAILED;
}

/* Resolve under ISO_LOCK, to a file, or with a NULL file to a folder's two extents, which are
 * not read here. Each descent consumes one component and keeps both child extents. Returns 0 or
 * iso_lookup's codes. */
static int iso_resolve(const char *path, IsoMember **file, NkIsoExtent folder[2]) {
    char copy[sizeof(s_folder->path)];
    memcpy(copy, path, strlen(path) + 1);
    char *save = NULL, *part = strtok_r(copy, "/\\", &save);
    NkIsoExtent primary = {s_reader->root_lba, s_reader->root_size};
    NkIsoExtent joliet = s_joliet;
    char prefix[sizeof(s_folder->path)] = {0};
    NkIsoExtent above[NK_ISO_MAX_DEPTH][2]; /* the folders passed: plain and long names */
    size_t count = 0;
    unsigned depth = 0;
    while (part) {
        if (++depth > NK_ISO_MAX_DEPTH) return iso_resolve_refused("ISO_PATH_DEPTH");
        if (!strcmp(part, "..")) return ISO_LOOKUP_FAILED;   /* the callers resolve it */
        char *next = strtok_r(NULL, "/\\", &save);
        if (!strcmp(part, ".")) {
            part = next;
            continue;
        }
        if (!iso_directory(prefix, primary, joliet)) return ISO_LOOKUP_FAILED;
        IsoMember *found = iso_find_member(part);
        if (!found) return ISO_LOOKUP_ABSENT;
        if (found->damage) return iso_resolve_refused(found->damage);
        if (found->info.is_symlink) return iso_resolve_refused("ISO_SYMLINK_REFUSED");
        if (file && !next) {
            if (found->info.is_dir) return ISO_LOOKUP_ABSENT;
            *file = found;
            return 0;
        }
        if (!found->info.is_dir) return ISO_LOOKUP_ABSENT;
        above[count][0] = primary;
        above[count++][1] = joliet;
        primary = found->child;
        joliet = found->joliet_child;
        size_t end = (size_t)(part - copy) + strlen(part);
        memcpy(prefix, path, end);
        prefix[end] = '\0';
        /* A cycle in the plain folders refuses the folder. One in the long names costs those
         * names (#5901); the kept entry forgets them, so that is said once. */
        bool cycle = false;
        for (size_t i = 0; i < count; i++) {
            if (iso_same_folder(primary, above[i][0])) return iso_resolve_refused("ISO_DIRECTORY_CYCLE");
            if (iso_same_folder(joliet, above[i][0]) || iso_same_folder(joliet, above[i][1])) cycle = true;
        }
        if (cycle) {
            if (!primary.size) return iso_resolve_refused("ISO_DIRECTORY_CYCLE");
            iso_plain_names_only("ISO_DIRECTORY_CYCLE", prefix);
            joliet = found->joliet_child = (NkIsoExtent){0};
        }
        part = next;
    }
    if (file) return ISO_LOOKUP_ABSENT;
    folder[0] = primary;
    folder[1] = joliet;
    return 0;
}

bool iso_find_file(const char *path, IsoMember *out) {
    char copy[sizeof(s_folder->path)];
    IsoMember *found;
    if (!iso_normalize_path(path, copy, sizeof(copy)) || iso_resolve(copy, &found, NULL) != 0) return false;
    *out = *found;
    return true;
}

const IsoDirectory *iso_find_folder(const char *path) {
    char copy[sizeof(s_folder->path)];
    NkIsoExtent folder[2];
    return iso_normalize_path(path, copy, sizeof(copy)) && iso_resolve(copy, NULL, folder) == 0 &&
                   iso_directory(copy, folder[0], folder[1]) ? &s_folder->dir : NULL;
}

int iso_lookup(const char *guest_path, uint32_t *out_lba, uint32_t *out_size) {
    if (!guest_path || !out_lba || !out_size) return -1;

    char norm_path[512];
    if (!iso_normalize_path(guest_path, norm_path, sizeof(norm_path))) {
        return -1;
    }

    if (norm_path[0] == '\0') {
        return -1;
    }

    size_t orig_len = strlen(guest_path);
    if (orig_len > 0 && (guest_path[orig_len - 1] == '/' || guest_path[orig_len - 1] == '\\')) {
        return -1;
    }

    ISO_LOCK();
    if (ensure_reader_locked() != 0) {
        const int failed = get_iso_env() != NULL;   /* else this run has no disc to ask */
        ISO_UNLOCK();
        return failed ? ISO_LOOKUP_FAILED : ISO_LOOKUP_ABSENT;
    }

    /* An extent names sectors of the open image, so with no image it is not-found too. */
    uint32_t lba, size;
    if (iso_parse_sector_extent(norm_path, &lba, &size)) {
        /* The start must be on the disc. A size past the end of the image is kept as asked, and a
         * read then ends at the end of the image. What a PSP answers there is unmeasured. */
        if ((uint64_t)lba * SECTOR_SIZE >= iso_mods_end(s_reader->file_size)) {
            nk_iso_refuse("ISO_EXTENT_RANGE");
            ISO_UNLOCK();
            return -1;
        }
        *out_lba = lba;
        *out_size = size;
        ISO_UNLOCK();
        return 0;
    }

    IsoMember *member;
    int missed = iso_resolve(norm_path, &member, NULL);
    if (!missed && !iso_token(member, out_lba)) missed = ISO_LOOKUP_FAILED;
    if (missed) {
        ISO_UNLOCK();
        return missed;
    }

    *out_size = member->info.size;
    ISO_UNLOCK();
    return 0;
}

int iso_is_folder(const char *guest_path) {
    char path[512];
    if (!iso_normalize_path(guest_path, path, sizeof(path))) return 0;
    NkIsoExtent folder[2];
    ISO_LOCK();
    bool found = ensure_reader_locked() == 0 && iso_resolve(path, NULL, folder) == 0;
    ISO_UNLOCK();
    return found;
}

void iso_set_overlay(IsoOverlay overlay) {
    ISO_LOCK();
    s_overlay = overlay;
    ISO_UNLOCK();
}

int iso_read(uint32_t lba, uint32_t offset, void *dst, uint32_t bytes) {
    if (!dst) return -1;
    if (bytes == 0) return 0;

    uint64_t perf_started = sr_perf_now_ns();
    ISO_LOCK();
    if (ensure_reader_locked() != 0) {
        ISO_UNLOCK();
        if (perf_started) sr_perf_storage_read(SR_PERF_STORAGE_ISO, bytes, perf_started, 0);
        return -1;
    }

    const IsoMap *map = iso_map(lba);
    int rc;
    if (bytes > INT_MAX) {
        nk_iso_refuse("ISO_READ_RANGE");
        rc = -1;
    } else {
        rc = map ? iso_read_map(map, offset, dst, bytes)
                 : iso_read_sectors(lba, offset, dst, bytes);
        if (rc < 0) nk_iso_refuse("ISO_EXTENT_READ");
    }
    ISO_UNLOCK();
    if (perf_started) sr_perf_storage_read(SR_PERF_STORAGE_ISO, bytes, perf_started, rc >= 0);

    return rc;
}

int iso_sector_count(uint32_t *out_sectors) {
    if (!out_sectors) return -1;
    ISO_LOCK();
    if (ensure_reader_locked() != 0) {
        ISO_UNLOCK();
        return -1;
    }
    uint64_t sectors = iso_mods_end(nk_iso_reader_file_size(s_reader)) / 2048u;
    ISO_UNLOCK();
    if (sectors == 0u || sectors > UINT32_MAX) return -1;
    *out_sectors = (uint32_t)sectors;
    return 0;
}

static bool iso_list_name_matches(const IsoMember *m, const char *name) {
    /* At the root, a raw sector path takes precedence even over a primary name. */
    uint32_t lba, size;
    if (!s_folder->path[0] && iso_parse_sector_extent(name, &lba, &size)) return false;
    return iso_find_member(name) == m;
}

static bool iso_list_member(const IsoMember *m, IsoDirEntry *out) {
    IsoDirEntry entry = m->info;
    if ((m->rr_name || m->supplementary || m->alternate[0]) && !iso_list_name_matches(m, entry.name)) {
        /* Leave the cached aliases intact. Only the advertised name changes. */
        if (m->supplementary) return nk_iso_refuse("ISO_AMBIGUOUS_NAME");
        memset(entry.name, 0, sizeof(entry.name));
        iso_primary_name(m->original, entry.name);
        if (!iso_list_name_matches(m, entry.name)) return nk_iso_refuse("ISO_AMBIGUOUS_NAME");
    }
    *out = entry;
    return true;
}

/* The folder's entry at a listing index, which passes over its damaged entries, or NULL. */
static const IsoMember *iso_listed(uint32_t index) {
    if (!s_folder->dir.damaged) return index < s_folder->dir.count ? &s_folder->dir.members[index] : NULL;
    for (size_t i = 0; i < s_folder->dir.count; i++)
        if (!s_folder->dir.members[i].damage && index-- == 0) return &s_folder->dir.members[i];
    return NULL;
}

int iso_list(const char *guest_path, uint32_t index, IsoDirEntry *out) {
    char path[sizeof(s_folder->path)];
    if (!out || !iso_normalize_path(guest_path, path, sizeof(path))) return -1;
    ISO_LOCK();
    int rc = -1;
    NkIsoExtent folder[2];
    if (ensure_reader_locked() == 0 &&
        ((s_folder && !strcmp(path, s_folder->path)) ||
         (iso_resolve(path, NULL, folder) == 0 && iso_directory(path, folder[0], folder[1])))) {
        const IsoMember *member = iso_listed(index);
        rc = !member ? 0 : iso_list_member(member, out) ? 1 : -1;
    }
    ISO_UNLOCK();
    return rc;
}
