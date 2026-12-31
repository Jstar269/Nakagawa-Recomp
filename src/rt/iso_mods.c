// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* A mod folder's files in place of the disc's (#6047).
 *
 * The game sees a rebuilt disc. Nothing below a sector read knows about mods: a file that fits in
 * its old sectors keeps its place, with zeros after its last byte, a longer one gets new sectors
 * after the end of the image, and its directory record names the new place and size. So a path, a
 * listing, a stat, an "sce_lbn" name, the raw UMD device, a read ahead and an asynchronous read
 * all find the same bytes, because all of them end in iso_read. The image file is never written.
 *
 * SR_MODS_DIR names the folder that holds the mods and SR_MODS the ones that are on, by folder
 * name, separated by '/', the uppermost first. A mod holds files under the disc's own paths, such
 * as "PSP_GAME/USRDIR/data.bin". What lies beside its PSP_GAME folder is not looked at. When two
 * mods hold the same file, the upper one's is used.
 *
 * A mod is served whole or left out whole, with the reason in the log ("DISC_MODS:"): a game
 * whose data is half one version and half another fails in ways nobody can explain. The files are
 * checked once, when the image opens, and must stay as they were. One that is changed or taken
 * away while the game runs fails its reads by name. The disc's own bytes never take its place,
 * because the game may have read a part of the file, or its size, already. */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <limits.h>

#include "iso_internal.h"

#if defined(_WIN32) || defined(_WIN64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#elif defined(__3DS__) || defined(SR_CD_FAT)
#include <strings.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#define MODS_MAX 256u             /* mods in one run */
#define MODS_NAME_MAX 255u        /* bytes of a mod's folder name */
#define MODS_PATH_MAX 511u        /* bytes of a disc path, as iso_lookup takes them */
#define MODS_DEPTH_MAX 16u
#define MODS_FILES_MAX 65536u     /* files of all mods together */
#define MODS_FILE_BYTES_MAX 0x7fffffffu /* a guest reads sizes and positions as signed words */
#define MODS_OPEN_MAX 16u         /* host files kept open */

int iso_mods_active;

/* ---- The host's files ---- */

/* Which file it was when the mods were read. A read compares it again. */
typedef struct {
    uint64_t volume, index, size, changed, changed_ns;
} ModIdentity;

#if defined(_WIN32) || defined(_WIN64)
typedef HANDLE ModHandle;
#define MOD_NO_HANDLE INVALID_HANDLE_VALUE

/* The path in Windows' extended form, which no length or device name limits. */
static wchar_t *mod_wide(const char *path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *plain = n > 0 ? malloc((size_t)n * sizeof(wchar_t)) : NULL;
    if (!plain) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, plain, n);
    for (wchar_t *c = plain; *c; c++)
        if (*c == L'/') *c = L'\\';
    if (!wcsncmp(plain, L"\\\\?\\", 4)) return plain;
    DWORD need = GetFullPathNameW(plain, 0, NULL, NULL);
    wchar_t *full = need ? malloc(((size_t)need + 8u) * sizeof(wchar_t)) : NULL;
    if (full) {
        const bool share = plain[0] == L'\\' && plain[1] == L'\\';
        wchar_t *at = full + (share ? 6 : 4);   /* "\\server" becomes "\\?\UNC\server" */
        DWORD got = GetFullPathNameW(plain, need, at, NULL);
        if (!got || got >= need) {
            free(full);
            full = NULL;
        } else {
            memcpy(full, share ? L"\\\\?\\UNC" : L"\\\\?\\", (share ? 7u : 4u) * sizeof(wchar_t));
        }
    }
    free(plain);
    return full;
}

static void mod_close(ModHandle h) { CloseHandle(h); }

static bool mod_identity(ModHandle h, ModIdentity *id) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    *id = (ModIdentity){info.dwVolumeSerialNumber,
                        ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow,
                        ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow,
                        ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime, 0};
    return true;
}

static ModHandle mod_open(const char *path) {
    wchar_t *wide = mod_wide(path);
    if (!wide) return MOD_NO_HANDLE;
    ModHandle h = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (h != MOD_NO_HANDLE && GetFileType(h) != FILE_TYPE_DISK) {
        CloseHandle(h);
        return MOD_NO_HANDLE;
    }
    return h;
}

/* All `bytes` from `offset`, or false. */
static bool mod_pread(ModHandle h, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    while (bytes) {
        OVERLAPPED at = {0};
        at.Offset = offset;
        DWORD got = 0;
        if (!ReadFile(h, dst, bytes, &got, &at) || !got) return false;
        offset += got;
        dst += got;
        bytes -= got;
    }
    return true;
}
#elif defined(__3DS__) || defined(SR_CD_FAT)
typedef int ModHandle;
#define MOD_NO_HANDLE (-1)
static void mod_close(ModHandle h) { (void)h; }
static bool mod_identity(ModHandle h, ModIdentity *id) { (void)h; (void)id; return false; }
static ModHandle mod_open(const char *path) { (void)path; return MOD_NO_HANDLE; }
static bool mod_pread(ModHandle h, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    (void)h; (void)offset; (void)dst; (void)bytes;
    return false;
}
#else
typedef int ModHandle;
#define MOD_NO_HANDLE (-1)
static void mod_close(ModHandle h) { close(h); }

static bool mod_identity(ModHandle h, ModIdentity *id) {
    struct stat st;
    if (fstat(h, &st) != 0 || !S_ISREG(st.st_mode)) return false;
#if defined(__APPLE__)
    const uint64_t ns = (uint64_t)st.st_mtimespec.tv_nsec;
#else
    const uint64_t ns = (uint64_t)st.st_mtim.tv_nsec;
#endif
    *id = (ModIdentity){(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size, (uint64_t)st.st_mtime, ns};
    return true;
}

/* O_NONBLOCK, so a pipe that took the file's name cannot hold the game. */
static ModHandle mod_open(const char *path) {
    return open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
}

static bool mod_pread(ModHandle h, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    while (bytes) {
        ssize_t got = pread(h, dst, bytes, (off_t)offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        offset += (uint32_t)got;
        dst += got;
        bytes -= (uint32_t)got;
    }
    return true;
}
#endif

static bool mod_same_file(const ModIdentity *a, const ModIdentity *b) {
    return a->volume == b->volume && a->index == b->index && a->size == b->size && a->changed == b->changed &&
           a->changed_ns == b->changed_ns;
}

/* ---- What is served ---- */

typedef struct {
    char *path;                /* on the disc, '/' between the names, as the mod spells it */
    char *host;
    const char *mod;           /* the mod's name (s_names) */
    ModIdentity identity;
    uint32_t size;
    uint64_t record, joliet_record;    /* where its directory records stand in the image */
    uint32_t old_lba, old_sectors;
    uint32_t lba, sectors;     /* where the game finds it */
    bool shared;               /* another name on the disc has the same sectors, or some of them */
    bool lost, by_sector;      /* said once each */
} ModFile;

typedef struct {
    ModFile *items;
    size_t count, capacity;
} ModFiles;

typedef struct {
    ModHandle handle;
    const ModFile *file;       /* NULL: free */
    uint64_t used;
} ModOpen;

/* 16 bytes of a directory record: the first sector and the size, each in both byte orders. */
#define MODS_PATCH_BYTES 16u
typedef struct {
    uint64_t at;
    uint8_t bytes[MODS_PATCH_BYTES];
} ModPatch;

static ModFiles s_files;       /* sorted by record */
static ModFile **s_placed;     /* the ones that have sectors, sorted by lba */
static size_t s_placed_count;
static ModFile **s_moved;      /* the ones with new sectors, sorted by old_lba */
static size_t s_moved_count;
static ModPatch *s_patches;    /* sorted by position */
static size_t s_patch_count, s_patch_capacity;
static ModOpen s_open[MODS_OPEN_MAX];
static uint64_t s_open_clock;
static uint64_t s_first_new, s_end;    /* the first byte after the image's sectors, and the last new one's end */
static char *s_names;          /* SR_MODS with its separators cut */
static IsoModsState s_state;
static const char *s_lost_mod; /* a mod whose file was found changed, until iso_mods_lost takes it */

/* Files an enhancement package rewrites, below PSP_GAME/USRDIR, in lower case. Kept for the run. */
static char **s_kept;
static size_t s_kept_count;

static bool mods_grow(void **items, size_t count, size_t *capacity, size_t size) {
    if (count < *capacity) return true;
    size_t next = *capacity ? *capacity * 2u : 16u;
    void *grown = realloc(*items, next * size);
    if (!grown) return false;
    *items = grown;
    *capacity = next;
    return true;
}

static char *mods_join(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    char *out = malloc(na + nb + 2u);
    if (!out) return NULL;
    memcpy(out, a, na);
    if (na) out[na++] = '/';
    memcpy(out + na, b, nb + 1u);
    return out;
}

static void mods_files_free(ModFiles *files) {
    for (size_t i = 0; i < files->count; i++) {
        free(files->items[i].path);
        free(files->items[i].host);
    }
    free(files->items);
    *files = (ModFiles){0};
}

void iso_mods_clear(void) {
    iso_mods_active = 0;
    for (size_t i = 0; i < MODS_OPEN_MAX; i++) {
        if (s_open[i].file) mod_close(s_open[i].handle);
        s_open[i].file = NULL;
    }
    mods_files_free(&s_files);
    free(s_placed);
    s_placed = NULL;
    s_placed_count = 0;
    free(s_moved);
    s_moved = NULL;
    s_moved_count = 0;
    free(s_patches);
    s_patches = NULL;
    s_patch_count = s_patch_capacity = 0;
    s_end = s_first_new = 0;
    s_lost_mod = NULL;
    free(s_names);
    s_names = NULL;
    s_state = (IsoModsState){0};
}

/* ---- Reading ---- */

uint64_t iso_mods_end(uint64_t file_size) { return iso_mods_active ? s_end : file_size; }

bool iso_mods_one_file(uint64_t record, uint64_t joliet_record) {
    size_t low = 0, high = iso_mods_active ? s_files.count : 0u;
    while (low < high) {
        size_t mid = low + (high - low) / 2u;
        if (s_files.items[mid].record < record) low = mid + 1u;
        else high = mid;
    }
    return iso_mods_active && low < s_files.count && s_files.items[low].record == record &&
           s_files.items[low].joliet_record == joliet_record;
}

/* A name for the log: a mod's folder can hold any byte, and the log is a terminal. */
static const char *mods_shown(const char *name, char out[256]) {
    size_t n = 0;
    for (; name[n] && n < 255u; n++) out[n] = (unsigned char)name[n] < 0x20u || name[n] == 0x7f ? '?' : name[n];
    out[n] = '\0';
    return out;
}

static bool mod_file_lost(ModFile *f) {
    if (!f->lost) {
        char mod[256], path[256];
        f->lost = true;
        s_lost_mod = f->mod;
        fprintf(stderr, "DISC_MODS: '%s' was changed or taken away while the game runs; reads of %s fail until "
                "the next start\n", mods_shown(f->mod, mod), mods_shown(f->path, path));
    }
    return false;
}

/* The open host file, the same one that was checked at the start, or MOD_NO_HANDLE. */
static ModHandle mod_file_handle(ModFile *f) {
    ModOpen *slot = &s_open[0];
    ModIdentity now;
    for (size_t i = 0; i < MODS_OPEN_MAX; i++) {
        ModOpen *o = &s_open[i];
        if (o->file == f) {
            o->used = ++s_open_clock;
            return mod_identity(o->handle, &now) && mod_same_file(&now, &f->identity) ? o->handle : MOD_NO_HANDLE;
        }
        if (slot->file && (!o->file || o->used < slot->used)) slot = o;
    }
    ModHandle h = mod_open(f->host);
    if (h == MOD_NO_HANDLE) return h;
    if (!mod_identity(h, &now) || !mod_same_file(&now, &f->identity)) {
        mod_close(h);
        return MOD_NO_HANDLE;
    }
    if (slot->file) mod_close(slot->handle);
    *slot = (ModOpen){h, f, ++s_open_clock};
    return h;
}

/* `bytes` of the sectors that hold `f`, from `offset`: its own, then zeros. */
static bool mod_file_read(ModFile *f, uint64_t offset, uint8_t *dst, uint32_t bytes) {
    uint32_t own = offset < f->size ? f->size - (uint32_t)offset : 0u;
    if (own > bytes) own = bytes;
    if (own) {
        ModHandle h = f->lost ? MOD_NO_HANDLE : mod_file_handle(f);
        if (h == MOD_NO_HANDLE || !mod_pread(h, (uint32_t)offset, dst, own)) return mod_file_lost(f);
    }
    memset(dst + own, 0, bytes - own);
    return true;
}

void iso_mods_patch(uint64_t at, uint8_t *dst, uint32_t bytes) {
    size_t low = 0, high = s_patch_count;
    while (low < high) {   /* the first patch that ends after `at` */
        size_t mid = low + (high - low) / 2u;
        if (s_patches[mid].at + MODS_PATCH_BYTES <= at) low = mid + 1u;
        else high = mid;
    }
    for (; low < s_patch_count && s_patches[low].at < at + bytes; low++) {
        const ModPatch *p = &s_patches[low];
        for (uint32_t i = 0; i < MODS_PATCH_BYTES; i++)
            if (p->at + i >= at && p->at + i < at + bytes) dst[p->at + i - at] = p->bytes[i];
    }
}

/* The old sectors of a file that moved still hold the disc's bytes, as on a rebuilt disc. A game
 * that keeps sector numbers of its own goes on reading them there, and that is said once. */
static void mods_note_old_sectors(uint64_t at, uint64_t end) {
    size_t low = 0, high = s_moved_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2u;
        const ModFile *f = s_moved[mid];
        if (((uint64_t)f->old_lba + f->old_sectors) * SECTOR_SIZE <= at) low = mid + 1u;
        else high = mid;
    }
    for (; low < s_moved_count && (uint64_t)s_moved[low]->old_lba * SECTOR_SIZE < end; low++) {
        ModFile *f = s_moved[low];
        char mod[256], path[256];
        if (f->by_sector) continue;
        f->by_sector = true;
        fprintf(stderr, "DISC_MODS: the game reads %s by a sector number of its own and gets the disc's bytes: the "
                "file of '%s' is longer than the disc's place for it\n", mods_shown(f->path, path),
                mods_shown(f->mod, mod));
    }
}

int iso_mods_read(uint32_t lba, uint32_t offset, uint8_t *dst, uint32_t bytes) {
    uint64_t at = (uint64_t)lba * SECTOR_SIZE + offset;
    if (at >= s_end) return 0;
    if (bytes > s_end - at) bytes = (uint32_t)(s_end - at);
    uint32_t done = 0;
    while (done < bytes) {
        size_t low = 0, high = s_placed_count;
        while (low < high) {   /* the first file whose sectors end after `at` */
            size_t mid = low + (high - low) / 2u;
            const ModFile *f = s_placed[mid];
            if (((uint64_t)f->lba + f->sectors) * SECTOR_SIZE <= at) low = mid + 1u;
            else high = mid;
        }
        ModFile *f = low < s_placed_count ? s_placed[low] : NULL;
        const uint64_t start = f ? (uint64_t)f->lba * SECTOR_SIZE : s_end;
        uint32_t n = bytes - done;
        if (f && at >= start) {
            const uint64_t left = start + (uint64_t)f->sectors * SECTOR_SIZE - at;
            if (n > left) n = (uint32_t)left;
            if (!mod_file_read(f, at - start, dst + done, n)) return -1;
        } else {
            if (n > start - at) n = (uint32_t)(start - at);
            const int got = nk_iso_reader_read(s_reader, 0, at, dst + done, n);
            if (got < 0) return -1;
            iso_mods_patch(at, dst + done, (uint32_t)got);
            mods_note_old_sectors(at, at + n);
            if ((uint32_t)got < n) {
                /* Zeros only for the rest of the image's last sector, which new sectors follow. */
                if (at + (uint32_t)got != s_reader->file_size) return (int)(done + (uint32_t)got);
                memset(dst + done + got, 0, n - (uint32_t)got);
            }
        }
        at += n;
        done += n;
    }
    return (int)done;
}

/* ---- Loading ---- */

/* Why the mod is left out, and at which file; the caller says it. */
typedef struct {
    const char *why;
    char path[256];
} ModFault;

static bool mods_fault(ModFault *fault, const char *why, const char *path) {
    fault->why = why;
    mods_shown(path, fault->path);
    return false;
}

#define MODS_NO_MEMORY "there is not enough memory"

static char *mods_env(const char *name) {
#if defined(_WIN32) || defined(_WIN64)
    wchar_t wide[64];
    size_t n = strlen(name);
    if (n >= sizeof(wide) / sizeof(wide[0])) return NULL;
    for (size_t i = 0; i <= n; i++) wide[i] = (wchar_t)(unsigned char)name[i];
    const wchar_t *value = _wgetenv(wide);
    if (!value || !value[0]) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, value, -1, NULL, 0, NULL, NULL);
    char *out = need > 0 ? malloc((size_t)need) : NULL;
    if (out) WideCharToMultiByte(CP_UTF8, 0, value, -1, out, need, NULL, NULL);
    return out;
#else
    const char *value = getenv(name);
    if (!value || !value[0]) return NULL;
    size_t n = strlen(value) + 1u;
    char *out = malloc(n);
    if (out) memcpy(out, value, n);
    return out;
#endif
}

static bool mods_env_set(const char *value) { return value && value[0]; }

/* A run that must play the original game, as for cheats (cheats.h). */
static IsoModsOff mods_off_for_run(void) {
    const char *online = getenv("SR_ADHOC_ENABLED");
    if (online && strcmp(online, "1") == 0) return ISO_MODS_OFF_ONLINE;
    if (mods_env_set(getenv("SR_RECORD")) || mods_env_set(getenv("SR_REPLAY"))) return ISO_MODS_OFF_RECORDING;
    if (mods_env_set(getenv("SR_SAVESTATE_DIR")) || mods_env_set(getenv("SR_LOADSTATE"))) return ISO_MODS_OFF_STATES;
    if (mods_env_set(getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES"))) return ISO_MODS_OFF_ACCEPTANCE;
    return ISO_MODS_OFF_NOT;
}

static const char *mods_off_words(IsoModsOff off) {
    switch (off) {
    case ISO_MODS_OFF_ONLINE:
        return "Online play or Local play is on (SR_ADHOC_ENABLED), and there everyone plays the original game";
    case ISO_MODS_OFF_RECORDING:
        return "this run records or replays (SR_RECORD, SR_REPLAY), and a recording has to replay without a mod";
    case ISO_MODS_OFF_STATES:
        return "this run saves or loads states (SR_SAVESTATE_DIR, SR_LOADSTATE), and a state has to replay without "
               "a mod";
    case ISO_MODS_OFF_ACCEPTANCE:
        return "this run is an acceptance checkpoint (SR_HEADLESS_ACCEPT_PRESENTED_FRAMES)";
    default:
        return "";
    }
}

/* What a file manager leaves in a folder, never part of a mod. */
static bool mods_host_litter(const char *name) {
    return name[0] == '.' || !strcasecmp(name, "Thumbs.db") || !strcasecmp(name, "desktop.ini");
}

/* A host name that would mean something else inside a disc path. */
static bool mods_name_usable(const char *name) {
    if (!name[0]) return false;
    for (const unsigned char *c = (const unsigned char *)name; *c; c++)
        if (*c < 0x20u || *c == 0x7fu || strchr("/\\:;", *c)) return false;
    return true;
}

static bool mods_starts(const uint8_t *data, size_t size, const char *magic) {
    return size >= 4u && memcmp(data, magic, 4u) == 0;
}

static bool mods_is_program(const uint8_t *data, size_t size) {
    return mods_starts(data, size, "\177ELF") || mods_starts(data, size, "~PSP") ||
           mods_starts(data, size, "~SCE") || (size >= 4u && memcmp(data, "\0PBP", 4u) == 0);
}

static bool mods_is_protected(const uint8_t *data, size_t size) { return size >= 4u && memcmp(data, "\0PGD", 4u) == 0; }

static bool mods_ends_with(const char *path, const char *tail) {
    size_t n = strlen(path), t = strlen(tail);
    return n >= t && !strcasecmp(path + n - t, tail);
}

static const char k_usrdir[] = "PSP_GAME/USRDIR/";

/* Whether the runtime reads this file from somewhere else as well, so a mod's would be half used. */
static const char *mods_kept_reason(const char *path) {
    const size_t usrdir = sizeof(k_usrdir) - 1u;
    if (strncasecmp(path, k_usrdir, usrdir) == 0)
        for (size_t i = 0; i < s_kept_count; i++)
            if (!strcasecmp(path + usrdir, s_kept[i]))
                return "an enhancement package of this game rewrites the same file";
    if (mods_ends_with(path, ".xb") && mods_env_set(getenv("SR_DATAROOT")))
        return "the runtime reads this archive from the game's unpacked data";
    return NULL;
}

/* Every place on the disc that a folder or a file takes. */
typedef struct {
    uint64_t start, end;       /* in sectors */
    uint64_t record;           /* the file's, 0 for a folder */
    bool long_name;            /* an entry that only the disc's long names have (Joliet) */
} ModExtent;

typedef struct {
    ModExtent *items;
    size_t count, capacity;
} ModExtents;

static ModExtents s_extents;   /* sorted by start, while the mods are read */

static bool mods_extent_add(ModExtents *all, uint32_t lba, uint32_t size, uint64_t record,
                            bool long_name) {
    if (!size) return true;
    if (!mods_grow((void **)&all->items, all->count, &all->capacity, sizeof(ModExtent))) return false;
    all->items[all->count++] = (ModExtent){lba, lba + ((uint64_t)size + SECTOR_SIZE - 1u) / SECTOR_SIZE, record,
                                             long_name};
    return true;
}

static bool mods_disc_extents(ModExtents *all) {
    char **folders = NULL;
    size_t count = 0, capacity = 0, next = 0;
    bool ok = mods_extent_add(all, s_reader->root_lba, s_reader->root_size, 0u, false) &&
              mods_grow((void **)&folders, 0u, &capacity, sizeof(char *)) &&
              (folders[0] = mods_join("", "")) != NULL;
    if (ok) count = 1;
    for (; ok && next < count; next++) {
        const IsoDirectory *dir = iso_find_folder(folders[next]);
        ok = dir != NULL && count < MODS_FILES_MAX;
        for (size_t i = 0; ok && i < dir->count; i++) {
            const IsoMember *m = &dir->members[i];
            if (m->info.is_symlink || m->damage) continue;   /* neither opens anything */
            if (m->info.is_dir) {
                ok = mods_extent_add(all, m->child.lba, m->child.size, 0u, false) &&
                     mods_extent_add(all, m->joliet_child.lba, m->joliet_child.size, 0u, false) &&
                     mods_grow((void **)&folders, count, &capacity, sizeof(char *)) &&
                     (folders[count] = mods_join(folders[next], m->info.name)) != NULL;
                if (ok) count++;
                ok = ok && strlen(folders[count - 1u]) <= MODS_PATH_MAX;
            } else if (m->count) {
                for (size_t k = 0; ok && k < m->count; k++)
                    ok = mods_extent_add(all, m->sections[k].lba, m->sections[k].size, m->record, m->supplementary);
            } else {
                ok = mods_extent_add(all, m->info.lba, m->info.size, m->record, m->supplementary);
            }
        }
    }
    for (size_t i = 0; i < count; i++) free(folders[i]);
    free(folders);
    return ok;
}

static int mods_by_start(const void *a, const void *b) {
    const ModExtent *x = a, *y = b;
    return (x->start > y->start) - (x->start < y->start);
}

/* Whether the disc's long names have an entry of their own for this file's sectors, or this entry
 * is one: only one of the two names would get the mod's file. */
static bool mods_second_long_name(const IsoMember *disc) {
    size_t low = 0, high = s_extents.count;
    while (low < high) {
        size_t mid = low + (high - low) / 2u;
        if (s_extents.items[mid].start < disc->info.lba) low = mid + 1u;
        else high = mid;
    }
    for (; disc->info.size && low < s_extents.count && s_extents.items[low].start == disc->info.lba; low++) {
        const ModExtent *e = &s_extents.items[low];
        if (e->record && e->record != disc->record && (e->long_name || disc->supplementary)) return true;
    }
    return false;
}

/* One file of a mod against the disc's. The first bytes of both tell a program and a protected file. */
static bool mods_check_file(ModFile *f, ModFault *fault) {
    const char *below = f->path + strlen("PSP_GAME/");
    if (!strchr(below, '/') || !strncasecmp(below, "SYSDIR/", 7u))
        return mods_fault(fault, "it replaces the game's program or its description, not its data", f->path);
    IsoMember disc;
    if (!iso_find_file(f->path, &disc))
        return mods_fault(fault, "the disc has no such file", f->path);
    if (disc.count) return mods_fault(fault, "the disc holds this file in several pieces", f->path);
    if (mods_second_long_name(&disc))
        return mods_fault(fault, "the disc has the same file under two names", f->path);
    const char *kept = mods_kept_reason(f->path);
    if (kept) return mods_fault(fault, kept, f->path);

    ModHandle h = mod_open(f->host);
    uint8_t ours[4], theirs[4];
    if (h == MOD_NO_HANDLE || !mod_identity(h, &f->identity)) {
        if (h != MOD_NO_HANDLE) mod_close(h);
        return mods_fault(fault, "the file can't be read", f->path);
    }
    const uint32_t head = f->identity.size < 4u ? (uint32_t)f->identity.size : 4u;
    const bool read = mod_pread(h, 0u, ours, head);
    mod_close(h);
    if (!read) return mods_fault(fault, "the file can't be read", f->path);
    if (f->identity.size > MODS_FILE_BYTES_MAX) return mods_fault(fault, "the file is 2 GiB or larger", f->path);
    const uint32_t disc_head = disc.info.size < 4u ? disc.info.size : 4u;
    if (disc_head && nk_iso_reader_read(s_reader, disc.info.lba, 0u, theirs, disc_head) != (int)disc_head)
        return mods_fault(fault, "the disc's own file can't be read", f->path);
    if (mods_is_program(ours, head) || mods_is_program(theirs, disc_head))
        return mods_fault(fault, "it replaces a program, and the game's programs are already translated", f->path);
    if (mods_is_protected(ours, head) != mods_is_protected(theirs, disc_head))
        return mods_fault(fault, "one of the two files is protected (PGD) and the other isn't", f->path);

    f->size = (uint32_t)f->identity.size;
    f->record = disc.record;
    f->joliet_record = disc.joliet_record;
    f->old_lba = disc.info.lba;
    f->old_sectors = (uint32_t)(((uint64_t)disc.info.size + SECTOR_SIZE - 1u) / SECTOR_SIZE);
    return true;
}

static bool mods_add_file(ModFiles *files, const char *mod, const char *host, const char *path, ModFault *fault) {
    if (files->count >= MODS_FILES_MAX) return mods_fault(fault, "it holds too many files", path);
    if (strlen(path) > MODS_PATH_MAX) return mods_fault(fault, "the path is too long", path);
    if (!mods_grow((void **)&files->items, files->count, &files->capacity, sizeof(ModFile)))
        return mods_fault(fault, MODS_NO_MEMORY, path);
    ModFile *f = &files->items[files->count];
    *f = (ModFile){.mod = mod, .path = mods_join("", path), .host = mods_join("", host)};
    files->count++;   /* mods_files_free frees what one failed join left */
    if (!f->path || !f->host) return mods_fault(fault, MODS_NO_MEMORY, path);
    if (!mods_check_file(f, fault)) return false;
    return true;
}

typedef enum { MOD_ENTRY_FILE, MOD_ENTRY_FOLDER, MOD_ENTRY_LINK, MOD_ENTRY_OTHER } ModEntryKind;

static bool mods_walk(ModFiles *files, const char *mod, const char *host, const char *path, unsigned depth,
                      ModFault *fault);

static bool mods_walk_entry(ModFiles *files, const char *mod, const char *host_dir, const char *path,
                            const char *name, ModEntryKind kind, unsigned depth, ModFault *fault) {
    if (mods_host_litter(name)) return true;
    /* At the mod's root only the disc's own folder counts: a read-me or a picture stays beside it. */
    if (!depth && strcasecmp(name, "PSP_GAME") != 0) return true;
    char *host = mods_join(host_dir, name), *disc = mods_join(path, depth ? name : "PSP_GAME");
    bool ok;
    if (!host || !disc) ok = mods_fault(fault, MODS_NO_MEMORY, name);
    else if (!mods_name_usable(name)) ok = mods_fault(fault, "no disc file can have this name", disc);
    else if (kind == MOD_ENTRY_LINK) ok = mods_fault(fault, "it is a link, and a mod must hold the file itself", disc);
    else if (kind == MOD_ENTRY_OTHER) ok = mods_fault(fault, "it is not a file", disc);
    else if (kind == MOD_ENTRY_FOLDER) ok = mods_walk(files, mod, host, disc, depth + 1u, fault);
    else if (!depth) ok = mods_fault(fault, "PSP_GAME is a file and must be a folder", disc);
    else ok = mods_add_file(files, mod, host, disc, fault);
    free(host);
    free(disc);
    return ok;
}

#if defined(_WIN32) || defined(_WIN64)
static ModEntryKind mods_entry_kind(DWORD attributes, DWORD tag) {
    /* A name surrogate is a link or a junction; other tags are, for example, a cloud drive's files. */
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) && (tag & 0x20000000u)) return MOD_ENTRY_LINK;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) return MOD_ENTRY_FOLDER;
    return attributes & FILE_ATTRIBUTE_DEVICE ? MOD_ENTRY_OTHER : MOD_ENTRY_FILE;
}

static bool mods_folder_is_link(const char *host) {
    wchar_t *wide = mod_wide(host);
    WIN32_FIND_DATAW found;
    HANDLE h = wide ? FindFirstFileW(wide, &found) : INVALID_HANDLE_VALUE;
    free(wide);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return mods_entry_kind(found.dwFileAttributes, found.dwReserved0) == MOD_ENTRY_LINK;
}

static bool mods_walk(ModFiles *files, const char *mod, const char *host, const char *path, unsigned depth,
                      ModFault *fault) {
    if (depth > MODS_DEPTH_MAX) return mods_fault(fault, "its folders are too deep", path);
    char *pattern = mods_join(host, "*");
    wchar_t *wide = pattern ? mod_wide(pattern) : NULL;
    free(pattern);
    WIN32_FIND_DATAW found;
    HANDLE h = wide ? FindFirstFileW(wide, &found) : INVALID_HANDLE_VALUE;
    free(wide);
    if (h == INVALID_HANDLE_VALUE) return mods_fault(fault, "the folder can't be read", path);
    bool ok = true;
    do {
        char name[1024];
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) continue;
        if (WideCharToMultiByte(CP_UTF8, 0, found.cFileName, -1, name, (int)sizeof(name), NULL, NULL) <= 0)
            ok = mods_fault(fault, "no disc file can have this name", path);
        else
            ok = mods_walk_entry(files, mod, host, path, name,
                                 mods_entry_kind(found.dwFileAttributes, found.dwReserved0), depth, fault);
    } while (ok && FindNextFileW(h, &found));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = mods_fault(fault, "the folder can't be read", path);
    FindClose(h);
    return ok;
}
#elif defined(__3DS__) || defined(SR_CD_FAT)
static bool mods_folder_is_link(const char *host) { (void)host; return false; }
static bool mods_walk(ModFiles *files, const char *mod, const char *host, const char *path, unsigned depth,
                      ModFault *fault) {
    (void)mods_walk_entry; (void)files; (void)mod; (void)host; (void)depth;
    return mods_fault(fault, "mods don't work on this device yet", path);
}
#else
static bool mods_folder_is_link(const char *host) {
    struct stat st;
    return lstat(host, &st) == 0 && S_ISLNK(st.st_mode);
}

static bool mods_walk(ModFiles *files, const char *mod, const char *host, const char *path, unsigned depth,
                      ModFault *fault) {
    if (depth > MODS_DEPTH_MAX) return mods_fault(fault, "its folders are too deep", path);
    DIR *dir = opendir(host);
    if (!dir) return mods_fault(fault, "the folder can't be read", path);
    bool ok = true;
    while (ok) {
        errno = 0;
        const struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) ok = mods_fault(fault, "the folder can't be read", path);
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            ok = mods_fault(fault, "the folder can't be read", path);
            break;
        }
        ok = mods_walk_entry(files, mod, host, path, e->d_name,
                             S_ISLNK(st.st_mode) ? MOD_ENTRY_LINK : S_ISDIR(st.st_mode) ? MOD_ENTRY_FOLDER :
                             S_ISREG(st.st_mode) ? MOD_ENTRY_FILE : MOD_ENTRY_OTHER, depth, fault);
    }
    closedir(dir);
    return ok;
}
#endif

static int mods_by_record(const void *a, const void *b) {
    const ModFile *x = a, *y = b;
    return (x->record > y->record) - (x->record < y->record);
}

static int mods_by_lba(const void *a, const void *b) {
    const ModFile *x = *(ModFile *const *)a, *y = *(ModFile *const *)b;
    return (x->lba > y->lba) - (x->lba < y->lba);
}

static int mods_by_old_lba(const void *a, const void *b) {
    const ModFile *x = *(ModFile *const *)a, *y = *(ModFile *const *)b;
    return (x->old_lba > y->old_lba) - (x->old_lba < y->old_lba);
}

static int mods_by_position(const void *a, const void *b) {
    const ModPatch *x = a, *y = b;
    return (x->at > y->at) - (x->at < y->at);
}

/* The files of one mod, or its fault. Two host names that mean one disc file ("a.bin" and
 * "A.BIN" on a file system that tells them apart) are a fault: which one is meant is not known. */
static bool mods_read_mod(ModFiles *files, const char *root, const char *mod, ModFault *fault) {
    if (!mods_name_usable(mod) || strlen(mod) > MODS_NAME_MAX || !strcmp(mod, ".") || !strcmp(mod, ".."))
        return mods_fault(fault, "it is not a folder's name", "");
    char *host = mods_join(root, mod);
    if (!host) return mods_fault(fault, MODS_NO_MEMORY, "");
    bool ok = !mods_folder_is_link(host) || mods_fault(fault, "it is a link, and a mod must be the folder itself", "");
    ok = ok && mods_walk(files, mod, host, "", 0u, fault);
    free(host);
    if (!ok) return false;
    if (!files->count) return mods_fault(fault, "it holds no file under PSP_GAME", "");
    qsort(files->items, files->count, sizeof(ModFile), mods_by_record);
    for (size_t i = 1; i < files->count; i++)
        if (files->items[i].record == files->items[i - 1u].record)
            return mods_fault(fault, "it holds this file twice", files->items[i].path);
    return true;
}

/* Give each file its sectors. One keeps the disc's place when it fits and the place is its own;
 * another name for the same sectors must go on finding the disc's bytes. */
static bool mods_place(ModFiles *files, const ModExtents *all) {
    uint64_t longest = 0, next = s_first_new / SECTOR_SIZE;
    for (size_t i = 0; i < all->count; i++)
        if (all->items[i].end - all->items[i].start > longest) longest = all->items[i].end - all->items[i].start;
    for (size_t i = 0; i < files->count; i++) {
        ModFile *f = &files->items[i];
        const uint64_t start = f->old_lba, end = start + f->old_sectors;
        const uint32_t sectors = (uint32_t)(((uint64_t)f->size + SECTOR_SIZE - 1u) / SECTOR_SIZE);
        const uint64_t from = start > longest ? start - longest : 0u;
        size_t low = 0, high = all->count;
        while (low < high) {
            size_t mid = low + (high - low) / 2u;
            if (all->items[mid].start < from) low = mid + 1u;
            else high = mid;
        }
        for (; low < all->count && all->items[low].start < end; low++)
            if (all->items[low].end > start && all->items[low].record != f->record) f->shared = true;
        if (sectors <= f->old_sectors && !f->shared) {
            f->lba = f->old_lba;
            f->sectors = f->old_sectors;
        } else {
            if (next + sectors >= UINT32_MAX - MODS_FILES_MAX) return false;
            f->lba = (uint32_t)next;
            f->sectors = sectors;
            next += sectors;
        }
    }
    s_end = next * SECTOR_SIZE;
    return true;
}

static void mods_put_both(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4u; i++) p[i] = p[7u - i] = (uint8_t)(value >> (8u * i));
}

static ModPatch *mods_patch_add(uint64_t at) {
    if (!mods_grow((void **)&s_patches, s_patch_count, &s_patch_capacity, sizeof(ModPatch))) return NULL;
    ModPatch *p = &s_patches[s_patch_count++];
    p->at = at;
    return p;
}

static bool mods_patch_record(uint64_t record, const ModFile *f) {
    ModPatch *p = mods_patch_add(record + 2u);
    if (!p) return false;
    mods_put_both(p->bytes, f->lba);
    mods_put_both(p->bytes + 8, f->size);
    return true;
}

/* The disc's new size, in the descriptor of every volume (ECMA-119 8.4.8 and 8.5.8): the plain names have one and
 * the long names (Joliet) another. The field is eight bytes; the eight behind it stay as they are. */
static bool mods_patch_volumes(void) {
    for (uint64_t at = 16u * SECTOR_SIZE; at + SECTOR_SIZE <= s_reader->file_size; at += SECTOR_SIZE) {
        uint8_t head[6];
        if (nk_iso_reader_read(s_reader, 0u, at, head, sizeof(head)) != (int)sizeof(head)) return false;
        if (memcmp(head + 1, "CD001", 5) != 0 || head[0] == 255u) return true;
        if (head[0] != 1u && head[0] != 2u) continue;
        ModPatch *p = mods_patch_add(at + 80u);
        if (!p || nk_iso_reader_read(s_reader, 0u, p->at, p->bytes, MODS_PATCH_BYTES) != (int)MODS_PATCH_BYTES)
            return false;
        mods_put_both(p->bytes, (uint32_t)(s_end / SECTOR_SIZE));
    }
    return true;
}

/* Lay out the chosen files, and only then serve them. */
static bool mods_serve(void) {
    s_first_new = (s_reader->file_size + SECTOR_SIZE - 1u) / SECTOR_SIZE * SECTOR_SIZE;
    if (!mods_place(&s_files, &s_extents)) return false;
    s_placed = malloc(s_files.count * sizeof(*s_placed));
    s_moved = malloc(s_files.count * sizeof(*s_moved));
    if (!s_placed || !s_moved) return false;
    for (size_t i = 0; i < s_files.count; i++) {
        ModFile *f = &s_files.items[i];
        if (!mods_patch_record(f->record, f)) return false;
        if (f->joliet_record && !mods_patch_record(f->joliet_record, f)) return false;
        if (f->sectors) s_placed[s_placed_count++] = f;
        if (f->lba != f->old_lba && f->old_sectors && !f->shared) s_moved[s_moved_count++] = f;
    }
    qsort(s_placed, s_placed_count, sizeof(*s_placed), mods_by_lba);
    qsort(s_moved, s_moved_count, sizeof(*s_moved), mods_by_old_lba);
    if (s_end > s_reader->file_size && s_end != s_first_new) {
        if (!mods_patch_volumes()) return false;
    } else {
        s_end = s_reader->file_size;
    }
    qsort(s_patches, s_patch_count, sizeof(*s_patches), mods_by_position);
    iso_forget_folders();   /* they were read from the disc's own records */
    iso_mods_active = 1;
    return true;
}

/* The upper mod's file wins. `files` is one mod's, sorted by record, and so is s_files. */
static bool mods_take(ModFiles *files) {
    size_t kept = 0;
    for (size_t i = 0; i < files->count; i++) {
        ModFile *f = &files->items[i];
        const ModFile *upper =
            s_files.count ? bsearch(f, s_files.items, s_files.count, sizeof(*f), mods_by_record) : NULL;
        if (upper) {
            char path[256], winner[256], loser[256];
            fprintf(stderr, "DISC_MODS: %s comes from '%s', not from '%s', which is below it\n",
                    mods_shown(f->path, path), mods_shown(upper->mod, winner), mods_shown(f->mod, loser));
            s_state.overruled++;
            free(f->path);
            free(f->host);
        } else {
            files->items[kept++] = *f;
        }
    }
    files->count = kept;
    if (!kept) return true;
    ModFile *all = realloc(s_files.items, (s_files.count + kept) * sizeof(*all));
    if (!all) return false;
    memcpy(all + s_files.count, files->items, kept * sizeof(*all));
    files->count = 0;   /* their strings are s_files' now */
    s_files.items = all;
    s_files.count = s_files.capacity = s_files.count + kept;
    qsort(all, s_files.count, sizeof(*all), mods_by_record);
    return true;
}

static void mods_left_out(const char *mod, const ModFault *fault) {
    char name[256];
    if (!s_state.left_out++) {
        (void)mods_shown(mod, s_state.first_left_out);
        s_state.first_reason = fault->why;
    }
    fprintf(stderr, "DISC_MODS: '%s' is left out: %s%s%s%s\n", mods_shown(mod, name), fault->why,
            fault->path[0] ? " (" : "", fault->path, fault->path[0] ? ")" : "");
}

void iso_mods_load(void) {
    iso_mods_clear();
    char *list = mods_env("SR_MODS");
    if (!list) return;
    s_state.asked = 1;
    s_state.off = mods_off_for_run();
    if (s_state.off) {
        fprintf(stderr, "DISC_MODS: off for this run: %s\n", mods_off_words(s_state.off));
        free(list);
        return;
    }
    char *root = mods_env("SR_MODS_DIR");
    if (!root) {
        s_state.off = ISO_MODS_OFF_NO_FOLDER;
        fprintf(stderr, "DISC_MODS: SR_MODS names mods, but SR_MODS_DIR names no folder; no mod is used\n");
        free(list);
        return;
    }
    for (size_t n = strlen(root); n > 1u && (root[n - 1u] == '/' || root[n - 1u] == '\\');) root[--n] = '\0';
    s_names = list;
    size_t asked = 0;
    bool readable = mods_disc_extents(&s_extents);
    qsort(s_extents.items, s_extents.count, sizeof(ModExtent), mods_by_start);
    for (char *mod = list, *end; readable && mod; mod = end) {
        end = strchr(mod, '/');
        if (end) *end++ = '\0';
        if (!mod[0]) continue;
        ModFault fault = {0};
        ModFiles files = {0};
        bool ok = ++asked <= MODS_MAX || mods_fault(&fault, "too many mods are on", "");
        for (const char *earlier = list; ok && earlier != mod; earlier += strlen(earlier) + 1u)
            if (earlier[0] && !strcmp(earlier, mod)) ok = mods_fault(&fault, "it is named twice", "");
        ok = ok && mods_read_mod(&files, root, mod, &fault);
        if (ok && !(ok = mods_take(&files))) (void)mods_fault(&fault, MODS_NO_MEMORY, "");
        if (ok) s_state.mods++;
        else mods_left_out(mod, &fault);
        mods_files_free(&files);
    }
    free(root);
    readable = readable && (!s_files.count || mods_serve());
    free(s_extents.items);
    s_extents = (ModExtents){0};
    if (!readable) {
        const IsoModsState was = s_state;
        fprintf(stderr, "DISC_MODS: the disc's folders can't all be read, or there is not enough memory; no mod is "
                "used\n");
        iso_mods_clear();
        iso_forget_folders();
        s_state = was;
        s_state.mods = 0;
        s_state.failed = 1;
        return;
    }
    s_state.files = (unsigned)s_files.count;
    if (s_state.files)
        fprintf(stderr, "DISC_MODS: on: %u mod%s, %u file%s in place of the disc's\n", s_state.mods,
                s_state.mods == 1u ? "" : "s", s_state.files, s_state.files == 1u ? "" : "s");
}

/* ---- For the rest of the runtime ---- */

void iso_mods_state(IsoModsState *out) {
    ISO_LOCK();
    *out = s_state;
    ISO_UNLOCK();
}

int iso_mods_lost(char mod[256]) {
    ISO_LOCK();
    const char *name = s_lost_mod;
    s_lost_mod = NULL;
    if (name) (void)mods_shown(name, mod);
    ISO_UNLOCK();
    return name != NULL;
}

int iso_mods_keep_disc_file(const char *usrdir_path) {
    char *copy = usrdir_path ? mods_join("", usrdir_path) : NULL;
    if (!copy) return 0;
    ISO_LOCK();
    char **grown = realloc(s_kept, (s_kept_count + 1u) * sizeof(*grown));
    if (grown) {
        s_kept = grown;
        s_kept[s_kept_count++] = copy;
    } else {
        free(copy);
    }
    ISO_UNLOCK();
    return grown != NULL;
}
