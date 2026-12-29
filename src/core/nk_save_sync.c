/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_save_sync.h"
#include "nk_psp_npumdimg.h"
#include "nk_zip.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <stdlib.h>
#include <string.h>

/* PSP savedata is flat. Bound a snapshot in memory to one eighth of a backup,
   and a history scan to the backup budget. Leave room for concurrent branches. */
#define FILES 256u /* a full byte of file indices, including system files */
#define BYTES (NK_ZIP_MAX_TOTAL_BYTES / 8u)
#define VERSIONS (NK_SYNC_KEEP * 4u)
#define SFO_BYTES (1024u * 1024u) /* player_saves_read_sfo */
#define RECORD (512u + FILES * (sizeof(NkSyncName) + sizeof(NkSyncId) + 32u))
#define PATH_CAP (NK_MAX_PATH * 2) /* picked path plus layout and digest */
typedef char Path[PATH_CAP];

static const char bad[] = "The sync folder has an incomplete or unsafe save.";
static const char io[] = "The sync folder is full or cannot be written.";
static const char changed[] = "The save changed. Check it again.";
static const char busy[] = "Close the game and try again.";
static const char layout[] = "This sync folder uses an unknown format.";
static const char absent[] = "The sync folder is missing or is a link.";

#ifdef NK_SAVES_TEST_SEAMS
int nk_sync_interrupt;
static bool step(void) { return nk_sync_interrupt <= 0 || --nk_sync_interrupt != 0; }
#else
static bool step(void) { return true; }
#endif

static bool join(Path out, const char *dir, const char *name) {
    int n = snprintf(out, PATH_CAP, "%s%c%s", dir, nk_platform_path_separator(), name);
    return n > 0 && n < PATH_CAP;
}

static bool plain(const char *dir) {
    Path path;
    if (!nk_platform_path_is_absolute(dir) || nk_platform_path_is_device(dir) ||
        strlen(dir) >= sizeof(path)) return false;
    strcpy(path, dir);
    for (char *p = path + 1; *p; ++p) {
        if (!nk_platform_is_path_separator(*p)) continue;
        *p = 0;
        bool ok = (p == path+2 && p[-1] == ':') || nk_platform_inspect_entry(path, &(uint64_t){0}) == NK_ENTRY_DIRECTORY;
        *p = nk_platform_path_separator();
        if (!ok) return false;
    }
    return nk_platform_inspect_entry(path, &(uint64_t){0}) == NK_ENTRY_DIRECTORY;
}

static bool leaf(const char *s) {
    size_t n = strlen(s);
    return n && n < sizeof(NkSyncName) && *s != '.' &&
           strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._- ") == n &&
           nk_zip_check_name(s, n, NULL) == NK_ZIP_OK;
}

bool nk_sync_device(const char *s) {
    return s && *s && strlen(s) < NK_SYNC_LABEL && *s != ' ' && s[strlen(s)-1] != ' ' &&
           !s[strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 -_")];
}

static void upper(char *s) {
    for (; *s; ++s) if (*s >= 'a' && *s <= 'z') *s -= 'a' - 'A';
}

static bool digest(const char *s) {
    return strlen(s) == sizeof(NkSyncId)-1 && !s[strspn(s, "0123456789abcdef")];
}

static void hash(const void *data, size_t n, NkSyncId out) {
    NkSha256 ctx;
    uint8_t bytes[32];
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, data, n);
    nk_sha256_finish(&ctx, bytes);
    nk_hex_encode(bytes, sizeof(bytes), out);
}

static bool read_exact(const char *dir, const char *name, void *data, size_t n,
                       int64_t *date) {
    Path path;
    if (!plain(dir) || !join(path, dir, name)) return false;
    FILE *f = nk_platform_open_regular_file(path);
    if (!f) return false;
    NkFileWriteTime when;
    bool ok = fread(data, 1, n, f) == n && fgetc(f) == EOF && !ferror(f) &&
              (!date || nk_platform_file_write_time(f, &when));
    if (ok && date) *date = when.seconds;
    return !fclose(f) && ok;
}

static bool write_new(const char *dir, const char *name, const void *data, size_t n,
                      const int64_t *date) {
    Path path;
    if (!plain(dir) || !join(path, dir, name)) return false;
    FILE *f = nk_platform_fopen_private(path, "wbx");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n && step() &&
              (!date || nk_platform_set_file_write_time(f, (NkFileWriteTime){*date, 0})) &&
              nk_platform_sync_file(f);
    return !fclose(f) && ok;
}

typedef struct {
    char name[sizeof(NkSyncId) + 1];
    size_t size;
    bool dir;
} Entry;

typedef struct {
    Entry *entries;
    size_t count, cap;
    bool failed;
} Listing;

static bool reject(const char *name, void *ctx) {
    (void)name;
    ((Listing *)ctx)->failed = true;
    return false;
}

static bool collect(const NkDirSizedEntry *e, void *ctx) {
    Listing *l = ctx;
    if (l->count == l->cap ||
        strlen(e->name) >= sizeof(l->entries->name) || e->kind == NK_DIR_ENTRY_LINK ||
        (e->kind == NK_DIR_ENTRY_FILE && (e->links > 1 || e->bytes > BYTES)))
        return reject(e->name, l);
    Entry *item = &l->entries[l->count++];
    strcpy(item->name, e->name);
    item->size = (size_t)e->bytes;
    item->dir = e->kind == NK_DIR_ENTRY_DIR;
    return true;
}

static int order(const void *a, const void *b) {
    return nk_ascii_casecmp(((const Entry *)a)->name, ((const Entry *)b)->name);
}

static bool list(const char *dir, Entry *items, size_t cap, size_t *count) {
    Listing l = {items, 0, cap, false};
    if (!plain(dir) || !nk_platform_list_dir_sized(dir, collect, reject, &l) || l.failed)
        return false;
    qsort(items, l.count, sizeof(*items), order);
    for (size_t i = 1; i < l.count; ++i)
        if (!order(items+i-1, items+i)) return false;
    *count = l.count;
    return true;
}

typedef struct {
    Entry file[FILES];
    size_t count;
    unsigned char *data;
    char manifest[RECORD];
} Image;

static void display_text(char *p) {
    while (*p) {
        size_t n = nk_utf8_char_len((unsigned char *)p, strlen(p), NK_UTF8_REJECT_C1);
        if (!n) { *p = 0; break; }
        if ((unsigned char)*p < ' ' || *p == 127) *p = ' ';
        p += n;
    }
}

/* Rebuild the entire file list from the directory. No record text ever
   becomes a file name, a byte count or a path. */
static bool capture(const char *dir, Image *im, NkSyncVersion *v, uint64_t *budget) {
    if (!list(dir, im->file, FILES, &im->count)) return false;
    size_t total = 0;
    for (size_t i = 0; i < im->count; ++i) {
        Entry *e = im->file+i;
        if (e->dir || !leaf(e->name) || e->size > BYTES-total) return false;
        total += e->size;
    }
    if (total > *budget) return false;
    *budget -= total;
    im->data = malloc(total+1);
    if (!im->data) return false;
    size_t pos = 0, used = 0;
    bool sfo = false;
    for (size_t i = 0; i < im->count; ++i) {
        Entry *e = im->file+i;
        unsigned char *data = im->data + pos;
        int64_t date;
        if (!read_exact(dir, e->name, data, e->size, &date)) return false;
        upper(e->name);
        if (!strcmp(e->name, "PARAM.SFO")) {
            if (e->size > SFO_BYTES || e->size < 20 || memcmp(data, "\0PSF", 4) ||
                nk_read_le32(data+8) > e->size || nk_read_le32(data+12) > e->size ||
                nk_read_le32(data+16) > FILES || nk_read_le32(data+16) > (e->size-20)/16) return false;
            sfo = true;
            v->date = date;
            nk_psp_sfo_string(data, e->size, "SAVEDATA_TITLE", v->title, sizeof(v->title));
            if (!v->title[0]) nk_psp_sfo_string(data, e->size, "TITLE", v->title, sizeof(v->title));
            nk_psp_sfo_string(data, e->size, "SAVEDATA_DETAIL", v->detail, sizeof(v->detail));
            display_text(v->title);
            display_text(v->detail);
        }
        NkSyncId id;
        hash(data, e->size, id);
        int n = snprintf(im->manifest+used, RECORD-used, "%s %lu %s\n", id,
                         (unsigned long)e->size, e->name);
        if (n < 0 || (size_t)n >= RECORD-used) return false;
        used += (size_t)n;
        pos += e->size;
    }
    hash(im->manifest, used, v->content);
    return sfo;
}

bool nk_sync_matches(const char *folder, const char *content) {
    if (!*content) return nk_platform_path_missing(folder);
    Image *im = calloc(1, sizeof(*im));
    if (!im) return false;
    NkSyncVersion v = {0};
    uint64_t budget = BYTES;
    bool ok = capture(folder, im, &v, &budget) && !strcmp(v.content, content);
    free(im->data);
    free(im);
    return ok;
}

bool nk_sync_include(NkSyncList *l, const char *name) {
    if (!leaf(name)) return false;
    for (size_t i = 0; i < l->count; ++i)
        if (!nk_ascii_casecmp(l->names[i], name)) return true;
    if (l->count == NK_SYNC_SAVES) return false;
    strcpy(l->names[l->count++], name);
    return true;
}

static bool inside(const char *path, const char *base) {
    while (*base) if (!*path || !nk_platform_path_chars_equal(*path++, *base++)) return false;
    return !*path || *path == nk_platform_path_separator();
}

static bool make(const char *dir) {
    return nk_platform_mkdir_exclusive_private(dir) >= 0 && plain(dir);
}

/* Also recognise a second stick that this launcher has never used. */
static bool on_stick(const char *real) {
    Path dir, psp, saves;
    strcpy(dir, real);
    for (;;) {
        char *end = strrchr(dir, nk_platform_path_separator());
        if (!end) return false;
        if (!nk_ascii_casecmp(end+1, NK_MEMSTICK_STICK_NAME)) return true;
        if (join(psp, dir, "PSP") && nk_platform_inspect_entry(psp, &(uint64_t){0}) == NK_ENTRY_DIRECTORY &&
            join(saves, psp, "SAVEDATA") && nk_platform_inspect_entry(saves, &(uint64_t){0}) == NK_ENTRY_DIRECTORY)
            return true;
        *end = 0;
    }
}

/* Wine can report ERROR_MORE_DATA for a long final path even with a
   full-size buffer. Resolve the parent, accepting only literal, checked
   components after it. Never expand a short-name alias by guessing. */
static bool resolve(const char *folder, Path real) {
    if (nk_platform_real_path(folder, real, PATH_CAP)) return true;
#ifdef _WIN32
    Path parent;
    if (strlen(folder) >= sizeof(parent)) return false;
    strcpy(parent, folder);
    while (nk_platform_last_os_error() == ERROR_MORE_DATA) {
        char *end = strrchr(parent, '\\');
        if (!end || !leaf(end+1)) return false;
        *end = 0;
        if (nk_platform_real_path(parent, real, PATH_CAP)) {
            const char *rest = folder + strlen(parent);
            if (strlen(real) + strlen(rest) >= PATH_CAP) return false;
            strcat(real, rest);
            return plain(real);
        }
    }
#endif
    return false;
}

static const char *root(const NkSync *s, Path game, bool create) {
    Path real, path, dir, file;
    uint64_t space;
    if (!plain(s->folder) || !resolve(s->folder, real) || !join(dir, real, "Nakagawa"))
        return absent;
    for (int i = NK_PATH_CONFIG; i <= NK_PATH_SAVES; ++i) {
        if (!nk_platform_resolve_path((NkPathType)i, path, sizeof(path))) return absent;
        if (resolve(path, file) ? inside(real, file) : inside(real, path))
            return "Choose a folder outside Nakagawa and the Memory Stick.";
    }
    if (on_stick(real) || nk_platform_env_utf8("SR_MEMSTICK", path, sizeof(path)) < 0 ||
        (*path && nk_platform_real_path(path, file, sizeof(file)) && inside(real, file)))
        return "Choose a folder outside the Memory Stick.";
    if (!nk_platform_dir_usable(real) || nk_platform_folder_is_read_only(real) ||
        (nk_platform_available_disk_bytes(real, &space) && !space)) return io;
    if (game) {
        NkSyncName id;
        if (!leaf(s->game) || !nk_sync_device(s->device)) return bad;
        strcpy(id, s->game);
        upper(id);
        if (!join(game, dir, id)) return bad;
    }
    if (!join(file, dir, "version")) return bad;
    if (nk_platform_path_missing(dir) && !create) return NULL;
    if (!plain(dir) && (!create || !make(dir))) return absent;
    if (nk_platform_path_missing(file)) {
        /* Only an empty layout (or interrupted initialization) may start at 1. */
        Entry item;
        size_t n;
        if (!list(dir, &item, 1, &n) || (n && (item.dir || strcmp(item.name, "~version"))))
            return layout;
        if (!create) return NULL;
        if (!join(path, dir, "~version") || (n && (item.size > 2 || nk_remove_utf8(path))) ||
            !write_new(dir, "~version", "1\n", 2, NULL) ||
            nk_rename_noreplace_utf8(path, file) || !step()) return io;
    }
    char version[2];
    if (!read_exact(dir, "version", version, 2, NULL) || memcmp(version, "1\n", 2)) return layout;
    if (!game) return NULL;
    if (!nk_platform_path_missing(game) && !plain(game)) return absent;
    return create && !make(game) ? io : NULL;
}

const char *nk_sync_check_folder(const char *folder) {
    NkSync s = {.folder = folder};
    return root(&s, NULL, false);
}

const char *nk_sync_list(const NkSync *s, NkSyncList *names) {
    Path game;
    const char *err = root(s, game, false);
    if (err) return err;
    Entry *items = calloc(NK_SYNC_SAVES, sizeof(*items));
    if (!items) return bad;
    const char *dirs[] = {game, s->state};
    for (size_t d = 0; d < 2 && !err; ++d) {
        if (nk_platform_path_missing(dirs[d])) continue;
        size_t count;
        if (!list(dirs[d], items, NK_SYNC_SAVES, &count)) { err = bad; break; }
        for (size_t i = 0; i < count; ++i) {
            if (d && items[i].name[0] == '~') continue;
            if (items[i].dir != (d == 0) || strpbrk(items[i].name, "abcdefghijklmnopqrstuvwxyz") ||
                !nk_sync_include(names, items[i].name)) err = bad;
        }
    }
    free(items);
    return err;
}

typedef struct {
    NkSyncVersion v[VERSIONS];
    size_t count, heads;
    Path dir;
    Image image;
    char record[RECORD];
} Scan;

static bool record(Scan *a, const NkSyncPlan *p, NkSyncVersion *v) {
    int n = snprintf(a->record, RECORD, "1\n%s\n%s\n%lld\n%s\n%s\n%s\n%s",
                     p->game, p->save, (long long)v->date, v->device, v->parent,
                     v->other, a->image.manifest);
    if (n <= 0 || (size_t)n >= RECORD) return false;
    hash(a->record, (size_t)n, v->id);
    return true;
}

static const char *version(Scan *a, const NkSyncPlan *p, const char *id, NkSyncVersion *v,
                           uint64_t *budget) {
    Path dir, files;
    Entry entries[2];
    size_t n;
    if (!join(dir, a->dir, id) || !list(dir, entries, 2, &n) || n != 2 ||
        strcmp(entries[0].name, "files") || !entries[0].dir ||
        strcmp(entries[1].name, "record") || entries[1].dir ||
        !join(files, dir, "files")) return bad;
    n = entries[1].size;
    if (n >= RECORD || !read_exact(dir, "record", a->record, n, NULL) ||
        memchr(a->record, 0, n)) return bad;
    a->record[n] = 0;
    if (strncmp(a->record, "1\n", 2)) return layout;
    hash(a->record, n, v->id);
    if (strcmp(v->id, id)) return bad;
    char *field[7], *at = a->record;
    for (size_t i = 0; i < 7; ++i) {
        field[i] = at;
        at = strchr(at, '\n');
        if (!at) return bad;
        *at++ = 0;
    }
    /* At most 18 digits keeps conversion inside a signed 64-bit integer. */
    if (!nk_sync_device(field[4]) || (*field[5] && !digest(field[5])) ||
        (*field[6] && !digest(field[6])) || strlen(field[3]) > 18) return bad;
    strcpy(v->device, field[4]);
    strcpy(v->parent, field[5]);
    strcpy(v->other, field[6]);
    int64_t date = strtoll(field[3], NULL, 10);
    free(a->image.data);
    a->image.data = NULL;
    if (!capture(files, &a->image, v, budget)) return bad;
    v->date = date;
    return record(a, p, v) && !strcmp(id, v->id) ? NULL : bad;
}

static bool follows(const NkSyncVersion *v, const char *id) {
    return !strcmp(id, v->parent) || !strcmp(id, v->other);
}

static bool stopped(const NkSync *s) {
    return s->stop && s->stop(s->context);
}

static const char *scan(const NkSync *s, const char *save, const char *local, NkSyncPlan *p,
                        Scan *a) {
    Path game, state;
    memset(p, 0, sizeof(*p));
    const char *err = root(s, game, false);
    if (err) return err;
    if (!leaf(save)) return bad;
    strcpy(p->game, s->game);
    strcpy(p->save, save);
    upper(p->game);
    upper(p->save);
    if (!join(a->dir, game, p->save) || !join(state, s->state, p->save)) return bad;
    if (!nk_platform_path_missing(state) &&
        (!read_exact(s->state, p->save, p->base, sizeof(p->base)-1, NULL) || !digest(p->base)))
        return "This device cannot read its last sync.";
    uint64_t budget = NK_ZIP_MAX_TOTAL_BYTES;
    Entry items[VERSIONS * 2]; /* history plus stages and preserved conflicts */
    size_t count = 0;
    if (!nk_platform_path_missing(a->dir) && !list(a->dir, items, VERSIONS * 2, &count)) return bad;
    for (size_t i = 0; i < count; ++i) {
        if (stopped(s)) return busy;
        if (!items[i].dir) return bad;
        if (items[i].name[0] == '~') continue; /* a stage is never a version */
        if (items[i].name[0] == '+' && digest(items[i].name+1)) continue;
        if (!digest(items[i].name) || a->count == VERSIONS) return bad;
        err = version(a, p, items[i].name, &a->v[a->count++], &budget);
        if (err) return err;
    }
    hash(a->v, a->count * sizeof(*a->v), p->history);
    size_t heads = 0;
    const NkSyncVersion *tips[VERSIONS];
    NkSyncVersion *base = NULL;
    for (size_t i = 0; i < a->count; ++i) {
        NkSyncVersion *v = a->v+i;
        if (!strcmp(v->id, p->base)) base = v;
        bool head = true;
        for (size_t j = 0; j < a->count; ++j) if (follows(a->v+j, v->id)) head = false;
        if (head) tips[heads++] = v;
    }
    free(a->image.data);
    a->image.data = NULL;
    NkFileLock lock;
    if (stopped(s) || !nk_platform_file_lock_acquire(&lock, s->lock, 0)) return busy;
    if (local && !nk_platform_path_missing(local)) {
        budget = BYTES;
        if (!capture(local, &a->image, &p->here, &budget)) err = "Check the save on this device.";
        strcpy(p->here.device, s->device);
    }
    nk_platform_file_lock_release(&lock);
    if (err) return err;
    a->heads = heads;
    bool here = *p->here.content != 0;
    if (heads) p->there = *tips[0];
    if (heads > 1) {
        /* Only join the two copies shown. Another tip can have arrived
           while both devices were away from the folder. */
        if (!here && !*p->base) {
            p->folder_pair = true;
            p->here = *tips[1];
        } else if (here) {
            for (size_t i = 0; i < heads; ++i) {
                if (strcmp(tips[i]->content, p->here.content)) continue;
                strcpy(p->here.id, tips[i]->id);
                p->there = *tips[i ? 0 : 1];
                if (tips[i] == base) break;
            }
        }
    }
    if (*p->base && (!heads || !here)) p->action = NK_SYNC_MISSING;
    else if (!heads) p->action = here ? NK_SYNC_SEND : NK_SYNC_SAME;
    else if (heads > 1) p->action = NK_SYNC_CONFLICT;
    else if (!here) p->action = NK_SYNC_FETCH;
    else if (*p->base && !base) p->action = NK_SYNC_CONFLICT;
    else if (!strcmp(p->there.content, p->here.content)) p->action = NK_SYNC_SAME;
    else if (!base) p->action = NK_SYNC_CONFLICT;
    else if (!strcmp(p->there.id, base->id)) p->action = NK_SYNC_SEND;
    else if (!strcmp(p->here.content, base->content)) p->action = NK_SYNC_FETCH;
    else p->action = NK_SYNC_CONFLICT;
    return NULL;
}

static void release(Scan *a) {
    free(a->image.data);
    free(a);
}

const char *nk_sync_plan(const NkSync *s, const char *name, const char *local, NkSyncPlan *p) {
    Scan *a = calloc(1, sizeof(*a));
    if (!a) return bad;
    const char *err = scan(s, name, local, p, a);
    release(a);
    return err;
}

static bool put(const Image *im, const char *dir, const NkSyncVersion *v) {
    size_t pos = 0;
    for (size_t i = 0; i < im->count; ++i) {
        const Entry *e = im->file+i;
        if (!write_new(dir, e->name, im->data+pos, e->size,
                       !strcmp(e->name, "PARAM.SFO") ? &v->date : NULL)) return false;
        pos += e->size;
    }
    return nk_platform_sync_dir(dir) && nk_sync_matches(dir, v->content);
}

static bool fresh(const char *dir, Path out) {
    for (unsigned i = 0; i < VERSIONS; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "~%u", i);
        if (!plain(dir) || !join(out, dir, name)) return false;
        int r = nk_platform_mkdir_exclusive_private(out);
        if (r <= 0) return !r && step();
    }
    return false;
}

static const char *publish(const NkSync *s, Scan *a, const NkSyncPlan *p, NkSyncVersion *v) {
    Path game, tmp, files, part, final, dest;
    const char *err = root(s, game, true);
    if (err) return err;
    if (!make(a->dir) || !record(a, p, v) || !join(dest, a->dir, v->id) ||
        !fresh(a->dir, tmp) || !join(files, tmp, "files") || !make(files) ||
        !put(&a->image, files, v) || !join(part, tmp, "part") || !join(final, tmp, "record") ||
        !write_new(tmp, "part", a->record, strlen(a->record), NULL) ||
        !plain(tmp) || nk_rename_noreplace_utf8(part, final) || !step() ||
        !nk_platform_sync_dir(tmp) || stopped(s) || !plain(tmp) ||
        nk_rename_noreplace_utf8(tmp, dest) || !step() || !nk_platform_sync_dir(a->dir)) return io;
    return NULL;
}

/* Remove roots first so a cut never turns an ancestor into a second
   head. Set aside both parents of a choice, outside the active history. */
static const char *trim(Scan *a, const NkSyncPlan *p, size_t keep) {
    if (a->heads != 1) return NULL;
    while (a->count > keep) {
        size_t i;
        bool protect = false;
        for (i = 0; i < a->count; ++i) {
            bool root = true;
            protect = false;
            for (size_t j = 0; j < a->count; ++j) {
                if (follows(a->v+i, a->v[j].id)) root = false;
                if (*a->v[j].other && follows(a->v+j, a->v[i].id)) protect = true;
            }
            if (root) break;
        }
        if (i == a->count) return bad;
        NkSyncVersion check = {0};
        uint64_t budget = BYTES;
        const char *id = a->v[i].id;
        Path from, tmp, dir, file;
        char name[sizeof(NkSyncId)+1];
        snprintf(name, sizeof(name), "%c%s", protect ? '+' : '~', id);
        if (version(a, p, id, &check, &budget) || !join(from, a->dir, id) ||
            !join(tmp, a->dir, name) || !plain(from) ||
            nk_rename_noreplace_utf8(from, tmp) || !step() ||
            !join(dir, tmp, "files")) return io;
        a->v[i] = a->v[--a->count];
        if (protect) continue;
        for (size_t i = 0; i < a->image.count; ++i)
            if (!plain(dir) || !join(file, dir, a->image.file[i].name) ||
                nk_remove_utf8(file) || !step()) return io;
        if (!plain(tmp) || !nk_platform_remove_empty_dir(dir) || !step() ||
            !join(file, tmp, "record") || nk_remove_utf8(file) || !step() ||
            !nk_platform_remove_empty_dir(tmp) || !step()) return io;
    }
    return NULL;
}

static const char *apply(const NkSync *s, Scan *a, const NkSyncPlan *p, NkSyncAction choice) {
    Path tmp, state, file;
    bool conflict = p->action == NK_SYNC_CONFLICT;
    if (!conflict) choice = p->action;
    if (choice == NK_SYNC_MISSING) return "A save is missing on one side.";
    if (conflict && choice != NK_SYNC_SEND && choice != NK_SYNC_FETCH)
        return "Choose which save to use.";
    if (stopped(s)) return busy;
    if (conflict && choice == NK_SYNC_SEND && !*p->here.content) return bad;
    NkSyncVersion v = choice == NK_SYNC_SEND ? p->here : p->there;
    if (choice == NK_SYNC_FETCH || p->folder_pair) {
        if (!s->install) return bad;
        uint64_t budget = BYTES;
        NkSyncVersion check = {0};
        if (version(a, p, v.id, &check, &budget)) return changed;
        if (!fresh(s->stage, tmp)) return io;
        NkSyncPlan install = *p;
        if (p->folder_pair) {
            memset(&install.here, 0, sizeof(install.here));
            install.there = v;
        }
        if (!put(&a->image, tmp, &v) || stopped(s) ||
            !s->install(s->context, &install, tmp, v.content)) {
            nk_platform_remove_tree(tmp, NULL);
            return "The save could not be backed up or put in place.";
        }
        nk_platform_remove_tree(tmp, NULL);
    }
    bool send = choice == NK_SYNC_SEND || (conflict && a->heads > 1);
    if (send) {
        strcpy(v.parent, p->there.id);
        if (conflict) strcpy(v.other, *p->here.id ? p->here.id : p->there.id);
        strcpy(v.device, s->device);
        const char *err = publish(s, a, p, &v);
        if (err) return err;
        uint64_t budget = BYTES;
        NkSyncVersion check = {0};
        if (version(a, p, v.id, &check, &budget)) return changed;
    }
    if (*v.id && strcmp(p->base, v.id)) {
        if (!join(state, s->state, p->save) || !join(file, s->state, "~last") ||
            !plain(s->state) || (!nk_platform_path_missing(file) && nk_remove_utf8(file)) ||
            !write_new(s->state, "~last", v.id, strlen(v.id), NULL) ||
            nk_rename_utf8(file, state) || !step() || !nk_platform_sync_dir(s->state)) return io;
    }
    return conflict || stopped(s) ? NULL : trim(a, p, NK_SYNC_KEEP - (send ? 1u : 0u));
}

const char *nk_sync_apply(const NkSync *s, const char *local, const NkSyncPlan *p,
                          NkSyncAction choice) {
    Scan *a = calloc(1, sizeof(*a));
    if (!a) return bad;
    NkSyncPlan now;
    const char *err = scan(s, p->save, local, &now, a);
    if (!err && memcmp(&now, p, sizeof(now))) err = changed;
    if (!err) err = apply(s, a, &now, choice);
    release(a);
    return err;
}
