/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Experimental sceAtrac music replacement. Only the worker sees files. */
#define _POSIX_C_SOURCE 200809L
#include "music_pack.h"
#if !defined(__3DS__) && !defined(SR_LITE_PROFILE)
#include "ace.h"
#include "audio_resample.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_types.h"
#include "recomp.h"
#include "../player/ui/player_ui_vorbis.h"

#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "nk_win32_path.h"
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* One request per sceAtrac ID. Share a quarter of the texture pack's default
 * budget for stereo PCM, and compressed input to half that space. */
enum { IDS = 8, FRAME = 2048, PCM_BUDGET = 64 << 20, FILE_BYTES = PCM_BUDGET / 2,
       /* One album collection. A line fits a digest, leaf and two sample numbers. */
       LINES = 256, LINE = 256, NAME = 128, HEX = 64,
       /* Let cover art use at most one eighth of the Vorbis arena. */
       COMMENT_BYTES = PLAYER_UI_VORBIS_ARENA_BYTES / 8,
       TAGS = 256, CHUNK = 4096 };

typedef struct {
    char key[HEX + 1], name[NAME], stamp[65];
    uint32_t start, end;
} Entry;

typedef struct {
    int16_t *pcm;
    uint32_t frames, start, end;
} Song;

typedef struct {
    char key[HEX + 1];
    uint64_t revision;
    int pending;
    Song song;
} Slot;

static Slot slots[IDS];
static SDL_Thread *worker;
static SDL_Mutex *lock;
static SDL_Condition *change;
static int stopping;
static unsigned late;
#ifdef SR_HLE_THREAD_SELFTEST
static int hold;
static size_t test_budget = PCM_BUDGET;
#endif

typedef struct {
    Slot *slot;
    uint64_t revision;
} Request;

static bool cancelled(void *user) {
    if (!user) return false;
    Request *r = user;
    SDL_LockMutex(lock);
    bool stop = stopping || r->slot->revision != r->revision;
    SDL_UnlockMutex(lock);
    return stop;
}

/* One simple leaf. Keep Windows device names out on every host. */
static int safe_name(const char *s, int ogg) {
    const size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_");
    if (!n || n >= NAME || (ogg ? strcmp(s + n, ".ogg") : s[n])) return 0;
    if (n == 3 || n == 4) {
        char stem[5] = {0};
        for (size_t i = 0; i < n; i++) stem[i] = s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i];
        if (!strcmp(stem, "CON") || !strcmp(stem, "AUX") || !strcmp(stem, "PRN") ||
            !strcmp(stem, "NUL") || (n == 4 && stem[3] >= '0' && stem[3] <= '9' &&
            (!strncmp(stem, "COM", 3) || !strncmp(stem, "LPT", 3)))) return 0;
    }
    return 1;
}

#ifdef _WIN32
/* Hold both directories without delete sharing while opening the leaf. */
static HANDLE directory(const char *path) {
    WCHAR wide[32768];
    BY_HANDLE_FILE_INFORMATION info;
    if (!nk_win32_path(path, wide, 32768)) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(wide, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE && (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}
#endif

static FILE *open_leaf(const char *name) {
    char root[NK_MAX_PATH], disc[NAME];
    if (nk_platform_env_utf8("SR_USER_DATA_ROOT", root, sizeof(root)) != 1 ||
        !nk_platform_path_is_absolute(root) || nk_platform_path_is_device(root) ||
        nk_platform_env_utf8("SR_DISC_ID", disc, sizeof(disc)) != 1 || !safe_name(disc, 0)) return NULL;
#ifdef _WIN32
    char parent[NK_MAX_PATH], folder[NK_MAX_PATH], path[NK_MAX_PATH];
    if (root[1] != ':' || snprintf(parent, sizeof(parent), "%s\\music", root) >= NK_MAX_PATH ||
        snprintf(folder, sizeof(folder), "%s\\%s", parent, disc) >= NK_MAX_PATH ||
        snprintf(path, sizeof(path), "%s\\%s", folder, name) >= NK_MAX_PATH) return NULL;
    HANDLE a = directory(parent);
    if (a == INVALID_HANDLE_VALUE) return NULL;
    HANDLE b = directory(folder);
    FILE *f = b == INVALID_HANDLE_VALUE ? NULL : nk_platform_open_regular_file(path);
    if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    CloseHandle(a);
    BY_HANDLE_FILE_INFORMATION info;
    if (f && (!GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(f)), &info) || info.nNumberOfLinks != 1)) {
        fclose(f);
        return NULL;
    }
    return f;
#else
    const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    int fd = open(root, flags | O_DIRECTORY);
    const char *parts[] = {"music", disc, name};
    for (int i = 0; i < 3 && fd >= 0; i++) {
        int child = openat(fd, parts[i], flags | (i == 2 ? O_NONBLOCK | O_NOCTTY : O_DIRECTORY));
        close(fd);
        fd = child;
    }
    if (fd < 0) return NULL;
    struct stat st;
    FILE *f = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 ? fdopen(fd, "rb") : NULL;
    if (!f) close(fd);
    return f;
#endif
}

static const char *read_leaf(const char *name, size_t max, char stamp[65], unsigned char **data, size_t *len) {
    FILE *f = open_leaf(name);
    char before[65];
    if (!f) return "missing or unsafe file";
    const char *why = NULL;
    if (!nk_shared_file_stamp(f, before)) why = "cannot check file identity";
    else if (*stamp && strcmp(stamp, before)) why = "file changed";
    else {
        strcpy(stamp, before);
        NkReadFileStatus s = nk_read_stream_bounded(f, max, data, len);
        if (s != NK_READ_FILE_OK) why = s == NK_READ_FILE_TOO_LARGE ? "file too large" : "cannot read file";
    }
    fclose(f);
    return why;
}

static int unchanged(const char *name, const char *stamp) {
    char now[65];
    FILE *f = open_leaf(name);
    int ok = f && nk_shared_file_stamp(f, now) && !strcmp(stamp, now);
    if (f) fclose(f);
    return ok;
}

static char *trim(char *p) {
    p += strspn(p, " \t");
    size_t n = strlen(p);
    while (n && strchr(" \t\r", p[n - 1])) p[--n] = 0;
    return p;
}

static int number(const char *p, uint32_t *out) {
    uint64_t n = 0;
    if (!*p) return 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        n = n * 10 + (*p - '0');
        if (n > UINT32_MAX) return 0;
    }
    *out = (uint32_t)n;
    return 1;
}

/* Worker-owned index. Never apply half a damaged manifest. */
static Entry entries[LINES];
static unsigned count;
static char manifest[65];

static const char *parse(char *p, size_t len) {
    if (memchr(p, 0, len)) return "NUL in music.ini";
    for (unsigned line = 0; *p; line++) {
        if (line >= LINES) return "too many lines";
        char *key = p;
        p += strcspn(p, "\n");
        if (p - key > LINE) return "line too long";
        if (*p) *p++ = 0;
        key = trim(key);
        if (!*key || *key == '#') continue;
        char *name = strchr(key, '=');
        if (!name) return "missing =";
        *name++ = 0;
        if (strlen(trim(key)) != HEX || strspn(key, "0123456789abcdef") != HEX) return "bad fingerprint";
        for (unsigned i = 0; i < count; i++)
            if (!strcmp(key, entries[i].key)) return "duplicate fingerprint";
        Entry *e = &entries[count++];
        strcpy(e->key, key);
        char *start = strchr(name, ',');
        if (start) {
            *start++ = 0;
            char *end = strchr(start, ',');
            if (!end) return "missing loop end";
            *end++ = 0;
            if (!number(trim(start), &e->start) || !number(trim(end), &e->end) ||
                e->start >= e->end) return "bad loop";
        }
        name = trim(name);
        if (strlen(name) >= NAME || !safe_name(name, 1)) return "unsafe OGG name";
        strcpy(e->name, name);
    }
    return count ? NULL : "empty music.ini";
}

static uint32_t le32(const uint8_t *p) {
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static int comments(const uint8_t *p, size_t n, Entry *e) {
    if (n < 16 || memcmp(p, "\003vorbis", 7)) return 0;
    uint32_t vendor = le32(p + 7);
    if (vendor > n - 16) return 0;
    p += 11 + vendor;
    n -= 11 + vendor;
    uint32_t tags = le32(p);
    if (tags > TAGS) return 0;
    p += 4;
    n -= 4;
    uint32_t from = 0, to = 0, length = 0;
    int seen = 0;
    while (tags--) {
        if (n < 4) return 0;
        uint32_t size = le32(p);
        p += 4;
        n -= 4;
        if (size > n || memchr(p, 0, size)) return 0;
        if (!e->end && ((size >= 10 && !memcmp(p, "LOOPSTART=", 10)) ||
                        (size >= 8 && !memcmp(p, "LOOPEND=", 8)) ||
                        (size >= 11 && !memcmp(p, "LOOPLENGTH=", 11)))) {
            char tag[LINE + 1];
            if (size > LINE) return 0;
            memcpy(tag, p, size);
            tag[size] = 0;
            int bit = !strncmp(tag, "LOOPSTART=", 10) ? 1 : !strncmp(tag, "LOOPEND=", 8) ? 2 :
                      !strncmp(tag, "LOOPLENGTH=", 11) ? 4 : 0;
            if (bit && ((seen & bit) || !number(strchr(tag, '=') + 1,
                         bit == 1 ? &from : bit == 2 ? &to : &length))) return 0;
            seen |= bit;
        }
        p += size;
        n -= size;
    }
    if (seen) {
        if (seen == 5 && length <= UINT32_MAX - from) to = from + length;
        else if (seen != 3) return 0;
        if (to <= from) return 0;
        e->start = from;
        e->end = to;
    }
    return n == 1 && *p == 1;
}

/* RFC 3533. One complete logical stream. Reject broken lacing, including a
 * truncated final page, before giving the buffer to the pull decoder. */
static int pages(const uint8_t *p, size_t n, Entry *e, uint8_t *packet,
                 uint32_t *frames, Request *request) {
    size_t used = 0;
    int have_comments = 0;
    uint32_t serial = 0, seq = 0, table[256];
    int continued = 0;
    for (unsigned i = 0; i < 256; i++) {
        uint32_t r = i << 24;
        for (int j = 0; j < 8; j++) r = (r << 1) ^ ((r >> 31) ? 0x04c11db7u : 0);
        table[i] = r;
    }
    while (n) {
        if (cancelled(request) || n < 27 || memcmp(p, "OggS\0", 5) || !p[26] || le32(p + 18) != seq) return 0;
        size_t head = 27u + p[26], size = head, first = 0;
        if (head > n) return 0;
        for (size_t i = 27; i < head; i++) {
            size += p[i];
            if (!first && p[i] < 255) first = size;
        }
        if (size <= head || size > n ||
            p[5] != (continued | (seq ? 0 : 2) | (size == n ? 4 : 0))) return 0;
        if (!seq) {
            serial = le32(p + 14);
            if (head != 28 || size != head + 30 || memcmp(p + head, "\001vorbis", 7) ||
                p[head + 11] < 1 || p[head + 11] > 2) return 0;
        }
        if (le32(p + 14) != serial) return 0;
        if (seq && !have_comments) {
            size_t part = (first ? first : size) - head;
            if (part > COMMENT_BYTES - used) return 0;
            memcpy(packet + used, p + head, part);
            used += part;
            if (first) {
                if (!comments(packet, used, e)) return 0;
                have_comments = 1;
            }
        }
        if (size == n) {
            if (le32(p + 10)) return 0;  /* Over 32 bits exceeds the decoder's duration limit. */
            *frames = le32(p + 6);
        }
        uint32_t crc = 0;
        for (size_t i = 0; i < size; i++) {
            uint8_t b = i >= 22 && i < 26 ? 0 : p[i];
            crc = (crc << 8) ^ table[(crc >> 24) ^ b];
        }
        if (crc != le32(p + 22)) return 0;
        continued = p[head - 1] == 255;
        p += size;
        n -= size;
        seq++;
    }
    return seq >= 3 && have_comments && !continued;
}

static uint32_t output_frame(uint64_t frame, int rate) {
    return (uint32_t)(frame * SR_AUDIO_RESAMPLER_OUTPUT_RATE / rate);
}

/* The single worker owns the only in-flight decode. Count both buffers
 * during conversion. Native stereo hands its allocation straight through. */
static const char *inspect(const uint8_t *data, size_t size, Entry *e, Request *request,
                           size_t available, size_t *decoded) {
    uint8_t *packet = malloc(size < COMMENT_BYTES ? size : COMMENT_BYTES);
    if (!packet) return "out of memory";
    uint32_t frames = 0;
    int ok = pages(data, size, e, packet, &frames, request);
    free(packet);
    if (!ok) return "bad OGG pages or tags";
    /* The identification packet starts after the first page's one lace. */
    uint32_t rate = le32(data + 28 + 12);
    unsigned channels = data[28 + 11];
    if (rate < 8000 || rate > 192000 || !frames || frames > rate * PLAYER_UI_VORBIS_MAX_SECONDS)
        return "bad sample rate or duration";
    uint64_t source = (uint64_t)frames * channels * sizeof(int16_t);
    uint64_t extra = rate == SR_AUDIO_RESAMPLER_OUTPUT_RATE && channels == 2 ? 0 :
                     (uint64_t)output_frame(frames, rate) * 4;
    if (source + extra > available) return "shared music memory limit";
    *decoded = (size_t)source;
    return NULL;
}

static const char *convert(PlayerUiPcm *in, Entry *e, Song *out, Request *request) {
    int rate = in->sample_rate;
    out->frames = output_frame(in->frames, rate);
    out->start = output_frame(e->start, rate);
    out->end = output_frame(e->end, rate);
    if (e->end > in->frames || (e->end && out->start >= out->end)) return "loop outside track";
    if (!out->frames) return "bad converted length";
    if (rate == SR_AUDIO_RESAMPLER_OUTPUT_RATE && in->channels == 2) {
        out->pcm = in->samples;
        in->samples = NULL;
        return NULL;
    }
    out->pcm = malloc(out->frames * 4u);
    if (!out->pcm) return "out of memory";
    SrAudioResampler r = {0};
    int resample = rate != SR_AUDIO_RESAMPLER_OUTPUT_RATE;
    if (resample && !sr_audio_resampler_init(&r, rate)) return "cannot start resampler";
    /* Centre the 96-tap filter on the same samples as the original. Feed
     * zeros for the tail and discard its leading half-window. */
    const uint32_t half = 96u / 2;
    uint32_t skip = resample ? output_frame(half, rate) : 0;
    uint32_t total = (uint32_t)in->frames + (resample ? half : 0);
    uint32_t written = 0;
    for (uint32_t i = 0; i < total; i += CHUNK) {
        if (cancelled(request)) break;
        int16_t stereo[2 * CHUNK];
        uint32_t n = total - i > CHUNK ? CHUNK : total - i;
        memset(stereo, 0, n * 4u);
        for (uint32_t j = 0; j < n && i + j < in->frames; j++) {
            const int16_t *s = in->samples + (i + j) * in->channels;
            stereo[2 * j] = s[0];
            stereo[2 * j + 1] = s[in->channels - 1];
        }
        if (resample) {
            if (!sr_audio_resampler_push(&r, stereo, n)) break;
            if (skip) skip -= (uint32_t)sr_audio_resampler_pull(&r, stereo, skip);
            written += (uint32_t)sr_audio_resampler_pull(&r, out->pcm + 2 * written, out->frames - written);
        } else {
            memcpy(out->pcm + 2 * written, stereo, n * 4u);
            written += n;
        }
    }
    sr_audio_resampler_destroy(&r);
    return written == out->frames ? NULL : "resampling failed";
}

static const char *load(const char *key, Song *song, Request *request, size_t available, int cached) {
    uint8_t *data = NULL;
    size_t size = 0;
    const char *why;
    if (!*manifest) {
        why = read_leaf("music.ini", LINES * LINE, manifest, &data, &size);
        if (!why) why = parse((char *)data, size);
        free(data);
        data = NULL;
        if (why) {
            count = 0;
            return why;
        }
    }
    Entry *entry = NULL;
    for (unsigned i = 0; i < count; i++)
        if (!strcmp(entries[i].key, key)) entry = &entries[i];
    if (!entry) return NULL;
    if (cached)
        return unchanged("music.ini", manifest) && unchanged(entry->name, entry->stamp) ? NULL : "file changed";
    why = read_leaf(entry->name, FILE_BYTES, entry->stamp, &data, &size);
    Entry track = *entry;
    PlayerUiPcm in = {0};
    size_t decoded = 0;
    if (!why) why = inspect(data, size, &track, request, available, &decoded);
    if (!why && player_ui_vorbis_decode(data, size, decoded, cancelled, request, &in, NULL, 0) != PLAYER_UI_VORBIS_OK)
        why = "broken or unsupported Vorbis track";
    free(data);
    if (!why) why = convert(&in, &track, song, request);
    player_ui_pcm_free(&in);
    if (!why && (!unchanged("music.ini", manifest) || !unchanged(entry->name, entry->stamp)))
        why = "file changed";
    return why;
}

/* No allocation, file access or decode under the lock. An ID can be reused
 * while the worker is away. Only publish to the request that is still there. */
static int SDLCALL run(void *unused) {
    (void)unused;
    unsigned next = 0;
    SDL_LockMutex(lock);
    while (!stopping) {
#ifdef SR_HLE_THREAD_SELFTEST
        if (hold) {
            SDL_WaitCondition(change, lock);
            continue;
        }
#endif
        unsigned i = 0;
        while (i < IDS && !slots[(next + i) % IDS].pending) i++;
        if (i == IDS) {
            SDL_WaitCondition(change, lock);
            continue;
        }
        unsigned id = (next + i) % IDS;
        next = id + 1;
        Slot *s = &slots[id];
        char key[HEX + 1];
        strcpy(key, s->key);
        Request request = {s, s->revision};
        int cached = s->song.pcm != NULL;
        size_t available = PCM_BUDGET;
#ifdef SR_HLE_THREAD_SELFTEST
        available = test_budget;
#endif
        for (unsigned j = 0; j < IDS; j++) available -= slots[j].song.frames * 4u;
        SDL_UnlockMutex(lock);
        Song song = {0};
        const char *why = load(key, &song, &request, available, cached);
        SDL_LockMutex(lock);
        int current = !stopping && s->revision == request.revision;
        if (current) {
            if (cached && why) {
                song = s->song;
                s->song = (Song){0};
            } else if (!cached && !why) {
                s->song = song;
                song.pcm = NULL;
            }
            s->pending = 0;
            SDL_BroadcastCondition(change);
        }
        SDL_UnlockMutex(lock);
        if (current && why) fprintf(stderr, "MUSIC_PACK: %s skipped (%s)\n", key, why);
        free(song.pcm);
        SDL_LockMutex(lock);
    }
    SDL_UnlockMutex(lock);
    return 0;
}

static void finish(void) {
    if (worker) {
        SDL_LockMutex(lock);
        stopping = 1;
        SDL_SignalCondition(change);
        SDL_UnlockMutex(lock);
        SDL_WaitThread(worker, NULL);
        for (int i = 0; i < IDS; i++) free(slots[i].song.pcm);
        if (late) fprintf(stderr, "MUSIC_PACK: worker late for %u blocks, used the game's sound\n", late);
    }
    SDL_DestroyCondition(change);
    SDL_DestroyMutex(lock);
}

static int set(const char *value) { return value && *value; }
static int on(const char *value) { return value && !strcmp(value, "1"); }

int sr_music_enabled(void) {
    return g_ace_on && (on(getenv("SR_MUSIC_PACK")) || on(getenv("SR_MUSIC_DUMP"))) &&
           !on(getenv("SR_DETERMINISTIC_CLOCK")) && !set(getenv("SR_RECORD")) &&
           !set(getenv("SR_AUDIODUMP")) && !set(getenv("SR_REPLAY")) && !set(getenv("SR_VIDEOREC_DIR")) &&
           !set(getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES"));
}

/* Invalidate even a request already decoding outside the lock. */
void sr_music_release(unsigned id) {
    if (!worker) return;
    SDL_LockMutex(lock);
    Slot *s = &slots[id];
    int16_t *pcm = s->song.pcm;
    s->song = (Song){0};
    s->pending = 0;
    s->key[0] = 0;
    s->revision++;
    SDL_UnlockMutex(lock);
    free(pcm);
}

void sr_music_track(unsigned id, uint32_t codec, int length, int start, int end,
                    uint32_t address, uint32_t bytes) {
    char key[HEX + 1] = "";
    if (bytes) {
        NkSha256 hash;
        uint8_t digest[32], header[8];
        for (unsigned i = 0; i < 4; i++) {
            header[i] = (uint8_t)(codec >> (8 * i));
            header[i + 4] = (uint8_t)((uint32_t)length >> (8 * i));
        }
        nk_sha256_init(&hash);
        nk_sha256_update(&hash, header, sizeof(header));
        for (uint32_t i = 0; i < bytes; i++) {
            uint8_t b = MEM_R8(address + i);
            nk_sha256_update(&hash, &b, 1);
        }
        nk_sha256_finish(&hash, digest);
        for (int i = 0; i < 32; i++) snprintf(key + 2 * i, 3, "%02x", digest[i]);
    }
    if (!bytes && !on(getenv("SR_MUSIC_DUMP")))
        fprintf(stderr, "MUSIC_PACK: short coded prefix, using the game's sound\n");
    if (on(getenv("SR_MUSIC_DUMP"))) {
        fprintf(stderr, "MUSIC_DUMP: %s %s samples=%d loop=%d,%d\n",
                bytes ? key : "short prefix", codec == 0x1001 ? "ATRAC3" : "ATRAC3+", length, start, end);
        return;
    }
    if (!bytes) {
        sr_music_release(id);
        return;
    }
    if (!worker) {
        lock = SDL_CreateMutex();
        change = SDL_CreateCondition();
        if (!lock || !change || !(worker = SDL_CreateThread(run, "music", NULL))) {
            finish();
            fprintf(stderr, "MUSIC_PACK: cannot start worker\n");
            return;
        }
        atexit(finish);
    }
    SDL_LockMutex(lock);
    Slot *s = &slots[id];
    /* Reuse the PCM immediately on a restart. The worker rechecks both stamps. */
    int16_t *old = NULL;
    if (strcmp(s->key, key)) {
        old = s->song.pcm;
        s->song = (Song){0};
        strcpy(s->key, key);
        s->revision++;
    }
    s->pending = 1;
    SDL_SignalCondition(change);
    SDL_UnlockMutex(lock);
    free(old);
}

const int16_t *sr_music_samples(unsigned id, int position, int frames, int channels) {
    static int16_t block[FRAME * 2];
    if (!worker || !sr_music_enabled() || on(getenv("SR_MUSIC_DUMP")) || position < 0 ||
        frames <= 0 || frames > FRAME || (channels != 1 && channels != 2)) return NULL;
    SDL_LockMutex(lock);
    Slot *s = &slots[id];
    if (!s->song.pcm) {
        if (s->pending) late++;
        SDL_UnlockMutex(lock);
        return NULL;
    }
    const Song *song = &s->song;
    for (int i = 0; i < frames; i++) {
        uint32_t at = (uint32_t)position + i;
        if (song->end && at >= song->end)
            at = song->start + (at - song->start) % (song->end - song->start);
        int l = at < song->frames ? song->pcm[2 * at] : 0;
        int r = at < song->frames ? song->pcm[2 * at + 1] : 0;
        if (channels == 1) block[i] = (int16_t)((l + r) / 2);
        else {
            block[2 * i] = (int16_t)l;
            block[2 * i + 1] = (int16_t)r;
        }
    }
    SDL_UnlockMutex(lock);
    return block;
}

#ifdef SR_HLE_THREAD_SELFTEST
int sr_music_test_load(const char *key) {
    Song song = {0};
    int ok = !load(key, &song, NULL, PCM_BUDGET, 0) && song.pcm ? (int)song.end + 1 : 0;
    free(song.pcm);
    manifest[0] = 0;
    count = 0;
    memset(entries, 0, sizeof(entries));
    return ok;
}

void sr_music_test_budget(size_t bytes) {
    SDL_LockMutex(lock);
    test_budget = bytes ? bytes : PCM_BUDGET;
    SDL_UnlockMutex(lock);
}

unsigned sr_music_test_wait(int pause) {
    if (!worker) return 0;
    SDL_LockMutex(lock);
    hold = pause;
    SDL_BroadcastCondition(change);
    for (int i = 0; !hold && i < IDS; i++)
        while (slots[i].pending) SDL_WaitCondition(change, lock);
    SDL_UnlockMutex(lock);
    return 1;
}
#endif
#endif
