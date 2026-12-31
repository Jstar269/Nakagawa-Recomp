/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * Compressed disc images expanded once at import (src/core/nk_disc_expand.c,
 * src/core/nk_disc_chd.c).
 *
 * Every fixture is generated here from a synthetic ISO9660 image built in
 * memory (a PSP_GAME folder, a PARAM.SFO naming disc TEST00042, and a data
 * file of zero, pseudo-random, text and counting sectors). No disc image of
 * any game is involved. Writers in this file produce:
 *
 *   - CSO v1: DEFLATE blocks (fixed-Huffman with back-references, and stored
 *     DEFLATE blocks) plus stored CSO blocks, with index alignment 0 and 2;
 *   - CSO v2: LZ4-flagged blocks, DEFLATE blocks and blocks stored by size;
 *   - ZSO: LZ4 blocks with literals and overlapping matches, plus stored blocks;
 *   - CHD v5 DVD images: an uncompressed map (with an all-zero hunk) and a
 *     compressed map (a Huffman-coded type table) whose hunks use the CHD
 *     "zlib" codec (fixed-Huffman DEFLATE) or the "huff" codec, or are stored
 *     uncompressed.
 *
 * CHD coverage: libchdr's v5 header and metadata reader, the uncompressed and
 * compressed v5 map decoders, the hunk CRC check, the "zlib" codec path
 * (miniz's inflater over fixed-Huffman DEFLATE with back-references) and the
 * "huff" codec (a Huffman-coded tree, then one code per byte). The lzma, flac
 * and zstd codecs, the CD codecs and self/parent hunk references are covered
 * only by libchdr upstream: there is no chdman here to make them. The
 * DVD/CD/hard-disk decision is tested through the metadata tag each image
 * carries. Three of libchdr's local deltas are checked directly: a reused
 * Huffman decoder's lookup gaps, the FLAC codec's empty hunk, and the HUFF
 * codec's allocation checks under a failing malloc (the link wraps malloc).
 */

#if !defined(_WIN32) && !defined(_WIN64)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif

#include "native_test_isolation.h"
#include "nk_disc_chd.h"
#include "nk_disc_expand.h"
#include "nk_disc_verify.h"
#include "nk_iso.h"
#include "nk_platform.h"
#include "nk_psp_sha1.h"

#include "libchdr/bitstream.h"
#include "libchdr/huffman.h"
#include "../../third_party/libchdr/src/codec_flac.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define SECTOR 2048u
#define ISO_SECTORS 64u
#define ISO_BYTES (SECTOR * ISO_SECTORS)
#define DATA_FIRST 21u

static uint8_t g_iso[ISO_BYTES];
static uint8_t g_other_iso[ISO_BYTES]; /* an ISO9660 image with no PSP_GAME folder */
static char g_dir[NATIVE_TEST_PATH_MAX];
static int g_checks = 0;

/* With NK_TEST_WRAP_MALLOC the link wraps malloc (-Wl,--wrap=malloc: the
   native-core-tests recipe, and CMake where the linker has --wrap) so one
   chosen call can fail: s_malloc_fail_at counts down the calls still to pass,
   and the size of the call that failed is kept. */
#if defined(NK_TEST_WRAP_MALLOC)
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size);
static long s_malloc_fail_at = -1;
static size_t s_malloc_failed_size = 0;
void *__wrap_malloc(size_t size) {
    if (s_malloc_fail_at >= 0 && s_malloc_fail_at-- == 0) {
        s_malloc_failed_size = size;
        return NULL;
    }
    return __real_malloc(size);
}
#endif

/* With NK_TEST_WRAP_LOCK_RELEASE the link also wraps nk_platform_file_lock_release
   (-Wl,--wrap=nk_platform_file_lock_release, beside the malloc wrap) so a test can see
   what is on disk at the moment the import lets its lock go: s_lock_watch names a lock
   file, and each release counts whether that file was still there. */
#if defined(NK_TEST_WRAP_LOCK_RELEASE)
void __real_nk_platform_file_lock_release(NkFileLock *lock);
void __wrap_nk_platform_file_lock_release(NkFileLock *lock);
static const char *s_lock_watch = NULL;
static int s_lock_watch_releases = 0;
static int s_lock_watch_present = 0;
void __wrap_nk_platform_file_lock_release(NkFileLock *lock) {
    if (s_lock_watch && lock && lock->held) {
        s_lock_watch_releases++;
        if (!nk_platform_path_missing(s_lock_watch)) s_lock_watch_present++;
    }
    __real_nk_platform_file_lock_release(lock);
}
#endif

/* With NK_TEST_WRAP_SYNC the link also wraps nk_platform_sync_file and
   nk_platform_sync_dir (beside the malloc wrap) so one chosen flush can fail, as a full
   or failing drive makes it: each counter counts down the calls still to pass. When a
   flush fails, s_sync_watch (a record's path) is looked at. The folders flushed are kept
   in s_sync_dirs, so a test sees which folder each flush was for. */
#if defined(NK_TEST_WRAP_SYNC)
bool __real_nk_platform_sync_file(FILE *f);
bool __wrap_nk_platform_sync_file(FILE *f);
bool __real_nk_platform_sync_dir(const char *dir);
bool __wrap_nk_platform_sync_dir(const char *dir);
static long s_sync_file_fail_at = -1;
static long s_sync_dir_fail_at = -1;
static const char *s_sync_watch = NULL;
static bool s_sync_watch_present = false;
static char s_sync_dirs[2][NATIVE_TEST_PATH_MAX + 192];
static size_t s_sync_dir_count = 0;
static bool sync_fails(long *fail_at) {
    if (*fail_at < 0 || (*fail_at)-- != 0) return false;
    s_sync_watch_present = s_sync_watch && !nk_platform_path_missing(s_sync_watch);
    return true;
}
bool __wrap_nk_platform_sync_file(FILE *f) {
    return !sync_fails(&s_sync_file_fail_at) && __real_nk_platform_sync_file(f);
}
bool __wrap_nk_platform_sync_dir(const char *dir) {
    if (s_sync_dir_count < sizeof(s_sync_dirs) / sizeof(s_sync_dirs[0])) {
        snprintf(s_sync_dirs[s_sync_dir_count], sizeof(s_sync_dirs[0]), "%s", dir);
    }
    s_sync_dir_count++;
    return !sync_fails(&s_sync_dir_fail_at) && __real_nk_platform_sync_dir(dir);
}
#endif

#define CHECK(cond)                                                                    \
    do {                                                                               \
        g_checks++;                                                                    \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

/* ---- small helpers ----------------------------------------------------- */

static void path_in(char *out, size_t size, const char *name) {
    int n = snprintf(out, size, "%s%c%s", g_dir, nk_platform_path_separator(), name);
    assert(n > 0 && (size_t)n < size);
}

static void write_bytes(const char *path, const uint8_t *data, size_t size) {
    FILE *f = nk_fopen_utf8(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, size, f) == size);
    assert(fclose(f) == 0);
}

/* Gives a file one fixed write time (2020-01-01 00:00:00 UTC), through its own
   handle. Two files stamped so share a write time on every host, as two files
   written inside one tick of the host's clock do. */
static void stamp_write_time(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    FILETIME stamp;
    HANDLE file;
    stamp.dwLowDateTime = 0x69050000u;
    stamp.dwHighDateTime = 0x01D5C036u;
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                               NATIVE_TEST_PATH_MAX) > 0);
    file = CreateFileW(wide, FILE_WRITE_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    assert(SetFileTime(file, NULL, NULL, &stamp));
    assert(CloseHandle(file));
#else
    struct timespec times[2];
    int fd = open(path, O_WRONLY);
    assert(fd >= 0);
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = 1577836800;
    times[1].tv_nsec = 0;
    assert(futimens(fd, times) == 0);
    assert(close(fd) == 0);
#endif
}

static uint8_t *read_all(const char *path, size_t *size) {
    FILE *f = nk_fopen_utf8(path, "rb");
    uint8_t *data;
    long end;
    if (!f) return NULL;
    assert(fseek(f, 0, SEEK_END) == 0);
    end = ftell(f);
    assert(end >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    data = (uint8_t *)malloc((size_t)end + 1u);
    assert(data != NULL);
    assert(fread(data, 1, (size_t)end, f) == (size_t)end);
    fclose(f);
    *size = (size_t)end;
    return data;
}

static bool file_equals(const char *path, const uint8_t *expected, size_t size) {
    size_t got = 0;
    uint8_t *data = read_all(path, &got);
    bool same = data && got == size && memcmp(data, expected, size) == 0;
    free(data);
    return same;
}

static void put_le16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) { put_le16(p, v); put_le16(p + 2, v >> 16); }
static void put_le64(uint8_t *p, uint64_t v) { put_le32(p, (uint32_t)v); put_le32(p + 4, (uint32_t)(v >> 32)); }
static void put_be16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) { put_be16(p, v >> 16); put_be16(p + 2, v); }
static void put_be64(uint8_t *p, uint64_t v) { put_be32(p, (uint32_t)(v >> 32)); put_be32(p + 4, (uint32_t)v); }

/* A growable output buffer. */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    while (b->len + extra > b->cap) b->cap = b->cap ? b->cap * 2u : 4096u;
    b->data = (uint8_t *)realloc(b->data, b->cap);
    assert(b->data != NULL);
}

static void buf_put(Buf *b, const void *src, size_t n) {
    buf_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void buf_zero(Buf *b, size_t n) {
    buf_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

/* ---- the synthetic ISO -------------------------------------------------- */

static void iso_both32(uint8_t *p, uint32_t v) {
    put_le32(p, v);
    put_be32(p + 4, v);
}

static size_t iso_record(uint8_t *dir, size_t offset, const char *name, size_t name_len,
                         uint32_t lba, uint32_t size, bool is_dir) {
    size_t len = 33u + name_len + ((33u + name_len) & 1u);
    memset(dir + offset, 0, len);
    dir[offset] = (uint8_t)len;
    iso_both32(dir + offset + 2, lba);
    iso_both32(dir + offset + 10, size);
    dir[offset + 25] = is_dir ? 2u : 0u;
    dir[offset + 28] = 1;
    dir[offset + 31] = 1;
    dir[offset + 32] = (uint8_t)name_len;
    memcpy(dir + offset + 33, name, name_len);
    return len;
}

static size_t build_sfo(uint8_t *out, const char *disc_id) {
    const char *keys[4] = { "CATEGORY", "DISC_ID", "DISC_VERSION", "TITLE" };
    const char *values[4] = { "UG", disc_id, "1.00", "Synthetic Disc" };
    size_t key_start = 20u + 4u * 16u;
    size_t key_len = 0;
    size_t data_start;
    size_t data_len = 0;
    for (int i = 0; i < 4; i++) key_len += strlen(keys[i]) + 1u;
    data_start = key_start + ((key_len + 3u) & ~(size_t)3u);
    memcpy(out, "\0PSF", 4);
    put_le32(out + 4, 0x0101u);
    put_le32(out + 8, (uint32_t)key_start);
    put_le32(out + 12, (uint32_t)data_start);
    put_le32(out + 16, 4u);
    key_len = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t *entry = out + 20 + i * 16;
        size_t vlen = strlen(values[i]) + 1u;
        size_t vmax = (vlen + 3u) & ~(size_t)3u;
        put_le16(entry, (uint32_t)key_len);
        put_le16(entry + 2, 0x0204u);
        put_le32(entry + 4, (uint32_t)vlen);
        put_le32(entry + 8, (uint32_t)vmax);
        put_le32(entry + 12, (uint32_t)data_len);
        memcpy(out + key_start + key_len, keys[i], strlen(keys[i]) + 1u);
        memcpy(out + data_start + data_len, values[i], vlen);
        key_len += strlen(keys[i]) + 1u;
        data_len += vmax;
    }
    return data_start + data_len;
}

static void build_iso(uint8_t *image, bool psp) {
    uint8_t *pvd = image + 16u * SECTOR;
    uint8_t *root = image + 18u * SECTOR;
    uint32_t state = 0x2545F491u;
    size_t off;
    memset(image, 0, ISO_BYTES);
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    memcpy(pvd + 40, "SYNTHETIC_DISC                  ", 32);
    iso_both32(pvd + 80, ISO_SECTORS);
    iso_record(pvd, 156, "\0", 1, 18, SECTOR, true);
    image[17u * SECTOR] = 255;
    memcpy(image + 17u * SECTOR + 1, "CD001", 5);
    image[17u * SECTOR + 6] = 1;
    off = iso_record(root, 0, "\0", 1, 18, SECTOR, true);
    off += iso_record(root, off, "\1", 1, 18, SECTOR, true);
    if (psp) {
        uint8_t *game = image + 19u * SECTOR;
        size_t sfo_len = build_sfo(image + 20u * SECTOR, "TEST00042");
        size_t g = iso_record(game, 0, "\0", 1, 19, SECTOR, true);
        off += iso_record(root, off, "DATA.BIN;1", 10, DATA_FIRST,
                          (ISO_SECTORS - DATA_FIRST) * SECTOR, false);
        off += iso_record(root, off, "PSP_GAME", 8, 19, SECTOR, true);
        g += iso_record(game, g, "\1", 1, 18, SECTOR, true);
        iso_record(game, g, "PARAM.SFO;1", 11, 20, (uint32_t)sfo_len, false);
    } else {
        off += iso_record(root, off, "DATA.BIN;1", 10, DATA_FIRST,
                          (ISO_SECTORS - DATA_FIRST) * SECTOR, false);
    }
    (void)off;
    for (uint32_t s = DATA_FIRST; s < ISO_SECTORS; s++) {
        uint8_t *sector = image + (size_t)s * SECTOR;
        switch (s % 4u) {
        case 0: /* zeros */
            break;
        case 1: /* pseudo-random: does not compress */
            for (uint32_t i = 0; i < SECTOR; i++) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                sector[i] = (uint8_t)state;
            }
            break;
        case 2: { /* repeating text */
            static const char text[] = "synthetic disc data, sector pattern two. ";
            for (uint32_t i = 0; i < SECTOR; i++) sector[i] = (uint8_t)text[i % (sizeof(text) - 1u)];
            break;
        }
        default: /* counting */
            for (uint32_t i = 0; i < SECTOR; i++) sector[i] = (uint8_t)(i * 7u + s);
            break;
        }
    }
}

/* ---- DEFLATE writers (stored and fixed-Huffman blocks) ------------------- */

typedef struct {
    Buf *out;
    uint32_t acc;
    int bits;
} BitWriter;

static void bw_put(BitWriter *w, uint32_t value, int count) {
    for (int i = 0; i < count; i++) {
        w->acc |= ((value >> i) & 1u) << w->bits;
        if (++w->bits == 8) {
            uint8_t byte = (uint8_t)w->acc;
            buf_put(w->out, &byte, 1);
            w->acc = 0;
            w->bits = 0;
        }
    }
}

/* Huffman codes go most significant bit first. */
static void bw_code(BitWriter *w, uint32_t code, int length) {
    for (int i = length - 1; i >= 0; i--) bw_put(w, (code >> i) & 1u, 1);
}

static void bw_flush(BitWriter *w) {
    if (w->bits) bw_put(w, 0, 8 - w->bits);
}

static void fixed_symbol(BitWriter *w, uint32_t sym) {
    if (sym < 144u) bw_code(w, 0x30u + sym, 8);
    else if (sym < 256u) bw_code(w, 0x190u + (sym - 144u), 9);
    else if (sym < 280u) bw_code(w, sym - 256u, 7);
    else bw_code(w, 0xC0u + (sym - 280u), 8);
}

static void fixed_length(BitWriter *w, uint32_t length) {
    static const uint16_t base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227,
                                       258 };
    static const uint8_t extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    int code = 28;
    while (base[code] > length) code--;
    fixed_symbol(w, 257u + (uint32_t)code);
    bw_put(w, length - base[code], extra[code]);
    bw_code(w, 0, 5); /* distance code 0: distance 1 */
}

/* Raw DEFLATE, one fixed-Huffman block: runs of a repeated byte become
   distance-1 matches, everything else literals. */
static void deflate_fixed(Buf *out, const uint8_t *src, size_t n) {
    BitWriter w = { out, 0, 0 };
    size_t i = 0;
    bw_put(&w, 1, 1);
    bw_put(&w, 1, 2);
    while (i < n) {
        size_t run = 0;
        fixed_symbol(&w, src[i]);
        i++;
        while (i + run < n && src[i + run] == src[i - 1] && run < 258u) run++;
        if (run >= 3u) {
            fixed_length(&w, (uint32_t)run);
            i += run;
        }
    }
    fixed_symbol(&w, 256u);
    bw_flush(&w);
}

static void deflate_stored(Buf *out, const uint8_t *src, size_t n) {
    uint8_t head[5];
    assert(n <= 65535u);
    head[0] = 1;
    put_le16(head + 1, (uint32_t)n);
    put_le16(head + 3, (uint32_t)(~n & 0xFFFFu));
    buf_put(out, head, sizeof(head));
    buf_put(out, src, n);
}

/* ---- LZ4 block writer ------------------------------------------------------ */

static void lz4_length(Buf *out, size_t extra) {
    while (extra >= 255u) {
        uint8_t b = 255;
        buf_put(out, &b, 1);
        extra -= 255u;
    }
    {
        uint8_t b = (uint8_t)extra;
        buf_put(out, &b, 1);
    }
}

static void lz4_sequence(Buf *out, const uint8_t *lit, size_t lit_len, size_t offset,
                         size_t match_len) {
    uint8_t token = (uint8_t)((lit_len >= 15u ? 15u : lit_len) << 4);
    if (match_len) token |= (uint8_t)(match_len - 4u >= 15u ? 15u : match_len - 4u);
    buf_put(out, &token, 1);
    if (lit_len >= 15u) lz4_length(out, lit_len - 15u);
    buf_put(out, lit, lit_len);
    if (match_len) {
        uint8_t off[2];
        put_le16(off, (uint32_t)offset);
        buf_put(out, off, 2);
        if (match_len - 4u >= 15u) lz4_length(out, match_len - 19u);
    }
}

/* A greedy LZ4 block: offsets 1..64, the end-of-block rules kept (the last
   match starts 12 or more bytes before the end, the last 5 bytes are
   literals). */
static void lz4_compress(Buf *out, const uint8_t *src, size_t n) {
    size_t ip = 0;
    size_t anchor = 0;
    while (ip + 12u <= n) {
        size_t best_len = 0;
        size_t best_off = 0;
        size_t limit = n - 5u - ip;
        for (size_t off = 1; off <= 64u && off <= ip; off++) {
            size_t len = 0;
            while (len < limit && src[ip + len] == src[ip + len - off]) len++;
            if (len > best_len) {
                best_len = len;
                best_off = off;
            }
        }
        if (best_len >= 4u) {
            lz4_sequence(out, src + anchor, ip - anchor, best_off, best_len);
            ip += best_len;
            anchor = ip;
        } else {
            ip++;
        }
    }
    lz4_sequence(out, src + anchor, n - anchor, 0, 0);
}

/* ---- CSO / ZSO writer ----------------------------------------------------- */

typedef enum { BLOCK_STORED, BLOCK_DEFLATE_FIXED, BLOCK_DEFLATE_STORED, BLOCK_LZ4 } BlockKind;

static BlockKind cso_v1_kind(uint32_t block) {
    switch (block % 3u) {
    case 0: return BLOCK_DEFLATE_FIXED;
    case 1: return BLOCK_DEFLATE_STORED;
    default: return BLOCK_STORED;
    }
}

static BlockKind cso_v2_kind(uint32_t block) {
    switch (block % 3u) {
    case 0: return BLOCK_LZ4;
    case 1: return BLOCK_DEFLATE_FIXED;
    default: return BLOCK_STORED;
    }
}

static BlockKind zso_kind(uint32_t block) {
    return (block % 5u) == 4u ? BLOCK_STORED : BLOCK_LZ4;
}

/* Build a CISO/ZISO image of `iso`. version 1 or 2 for "CISO", 1 for "ZISO". */
static void build_ciso(Buf *out, const char *magic, uint8_t version, uint8_t align,
                       const uint8_t *iso, size_t iso_len, BlockKind (*kind)(uint32_t)) {
    uint32_t blocks = (uint32_t)(iso_len / SECTOR);
    size_t index_off = 24u;
    size_t pos;
    uint8_t header[24];
    memset(header, 0, sizeof(header));
    memcpy(header, magic, 4);
    put_le32(header + 4, 24u);
    put_le64(header + 8, iso_len);
    put_le32(header + 16, SECTOR);
    header[20] = version;
    header[21] = align;
    out->len = 0;
    buf_put(out, header, sizeof(header));
    buf_zero(out, ((size_t)blocks + 1u) * 4u);
    pos = out->len;
    for (uint32_t i = 0; i <= blocks; i++) {
        uint32_t entry;
        BlockKind k = i < blocks ? kind(i) : BLOCK_STORED;
        size_t pad = ((size_t)1u << align) - 1u;
        /* Pad each block start to the index alignment. */
        while (out->len & pad) buf_zero(out, 1);
        pos = out->len;
        entry = (uint32_t)(pos >> align);
        if (i < blocks) {
            const uint8_t *src = iso + (size_t)i * SECTOR;
            bool plain_flag = false;
            bool v2 = magic[0] == 'C' && version == 2u;
            size_t start = out->len;
            if (k == BLOCK_DEFLATE_FIXED) {
                deflate_fixed(out, src, SECTOR);
            } else if (k == BLOCK_DEFLATE_STORED) {
                deflate_stored(out, src, SECTOR);
            } else if (k == BLOCK_LZ4) {
                lz4_compress(out, src, SECTOR);
                plain_flag = v2; /* v2: the flag marks LZ4 */
            }
            /* v2 marks a stored block by its size, so a block that did not
               shrink is written stored, as a v2 writer does. */
            if (k == BLOCK_STORED || (v2 && out->len - start >= SECTOR)) {
                out->len = start;
                buf_put(out, src, SECTOR);
                plain_flag = !v2;
            }
            if (plain_flag) entry |= 0x80000000u;
        }
        put_le32(out->data + index_off + (size_t)i * 4u, entry);
    }
}

/* ---- CHD v5 writer ---------------------------------------------------------- */

static uint16_t crc16_ccitt(const uint8_t *data, size_t n) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)(data[i] << 8);
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

typedef struct {
    Buf *out;
    uint32_t acc;
    int bits;
} MsbWriter;

static void msb_put(MsbWriter *w, uint32_t value, int count) {
    for (int i = count - 1; i >= 0; i--) {
        w->acc = (w->acc << 1) | ((value >> i) & 1u);
        if (++w->bits == 8) {
            uint8_t byte = (uint8_t)w->acc;
            buf_put(w->out, &byte, 1);
            w->acc = 0;
            w->bits = 0;
        }
    }
}

static void msb_flush(MsbWriter *w) {
    while (w->bits) msb_put(w, 0, 1);
}

#define CHD_HUNK 4096u
#define CHD_TAG(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static int g_huff_hunks = 0; /* hunks huff_encode wrote, across all images */

/* CHD_MAP_COMPRESSED_HUFF: a compressed map whose codec 0 is libchdr's "huff". */
typedef enum { CHD_MAP_UNCOMPRESSED, CHD_MAP_COMPRESSED, CHD_MAP_COMPRESSED_HUFF } ChdMap;

/* One hunk in the CHD "huff" codec (libchdr_codec_huff.c): a code-length tree
   for the 256 byte values, itself Huffman-coded through a 24-symbol small tree,
   then one code per byte. Byte 0 gets the one-bit code 1; up to 128 other byte
   values get eight-bit codes 0 followed by a 7-bit rank, and the rest of the 128
   are padded with unused values so the code is complete, as libchdr's canonical
   code check requires. The small tree gives two-bit codes to its symbols 0 (the
   repeat escape, unused here), 1, 2 and 9 (code lengths 0, 1 and 8). Returns
   false, writing nothing, when the hunk has more than 128 distinct nonzero
   bytes or does not shrink. */
static bool huff_encode(Buf *out, const uint8_t *src, size_t n) {
    bool used[256] = { false };
    uint32_t rank[256] = { 0 };
    uint32_t count = 0;
    uint32_t next = 0;
    Buf bits = { NULL, 0, 0 };
    MsbWriter w = { &bits, 0, 0 };
    bool ok;
    for (size_t i = 0; i < n; i++) {
        if (src[i] != 0u && !used[src[i]]) {
            used[src[i]] = true;
            count++;
        }
    }
    if (count > 128u) return false;
    for (uint32_t s = 1; s < 256u && count < 128u; s++) {
        if (!used[s]) {
            used[s] = true;
            count++;
        }
    }
    for (uint32_t s = 1; s < 256u; s++) {
        if (used[s]) rank[s] = next++;
    }
    msb_put(&w, 2, 3); /* small-tree symbol 0: length 2 */
    msb_put(&w, 0, 3); /* lengths start at small-tree symbol 1 */
    for (uint32_t s = 1; s <= 10u; s++) {
        msb_put(&w, (s == 1u || s == 2u || s == 9u) ? 2u : (s == 10u ? 7u : 0u), 3);
    }
    for (uint32_t s = 0; s < 256u; s++) {
        /* small-tree symbol 1 + length: 1 -> 01, 2 -> 10, 9 -> 11 */
        msb_put(&w, s == 0u ? 2u : (used[s] ? 3u : 1u), 2);
    }
    for (size_t i = 0; i < n; i++) {
        if (src[i] == 0u) msb_put(&w, 1, 1);
        else msb_put(&w, rank[src[i]], 8);
    }
    msb_flush(&w);
    ok = bits.len < n;
    if (ok) {
        buf_put(out, bits.data, bits.len);
        g_huff_hunks++;
    }
    free(bits.data);
    return ok;
}

/* A CHD v5 image of `iso` with one metadata entry (`meta_tag`). */
static void build_chd(Buf *out, const uint8_t *iso, size_t iso_len, ChdMap map, uint32_t meta_tag) {
    uint32_t hunks = (uint32_t)((iso_len + CHD_HUNK - 1u) / CHD_HUNK);
    uint8_t header[124];
    size_t meta_off = 124u;
    size_t map_off;
    memset(header, 0, sizeof(header));
    memcpy(header, "MComprHD", 8);
    put_be32(header + 8, 124u);
    put_be32(header + 12, 5u);
    if (map == CHD_MAP_COMPRESSED) put_be32(header + 16, CHD_TAG('z', 'l', 'i', 'b'));
    if (map == CHD_MAP_COMPRESSED_HUFF) put_be32(header + 16, CHD_TAG('h', 'u', 'f', 'f'));
    put_be64(header + 32, iso_len);
    put_be64(header + 48, meta_off);
    put_be32(header + 56, CHD_HUNK);
    put_be32(header + 60, SECTOR);
    out->len = 0;
    buf_put(out, header, sizeof(header));
    {
        static const char text[] = "synthetic";
        uint8_t meta[16];
        put_be32(meta, meta_tag);
        put_be32(meta + 4, (uint32_t)sizeof(text));
        put_be64(meta + 8, 0);
        buf_put(out, meta, sizeof(meta));
        buf_put(out, text, sizeof(text));
    }
    map_off = out->len;
    put_be64(out->data + 40, map_off);

    if (map == CHD_MAP_UNCOMPRESSED) {
        /* Entries are hunk-aligned offsets / hunk size; 0 is an all-zero hunk. */
        size_t data_off;
        buf_zero(out, (size_t)hunks * 4u);
        while (out->len % CHD_HUNK) buf_zero(out, 1);
        data_off = out->len;
        for (uint32_t h = 0; h < hunks; h++) {
            const uint8_t *src = iso + (size_t)h * CHD_HUNK;
            bool zero = true;
            for (uint32_t i = 0; i < CHD_HUNK; i++) zero = zero && src[i] == 0;
            if (zero && h != 0u) continue; /* leave the entry 0 */
            put_be32(out->data + map_off + (size_t)h * 4u, (uint32_t)(out->len / CHD_HUNK));
            buf_put(out, src, CHD_HUNK);
        }
        (void)data_off;
        return;
    }

    /* Compressed map: hunk payloads first (in a side buffer), then the map. */
    {
        Buf payload = { NULL, 0, 0 };
        Buf bits = { NULL, 0, 0 };
        MsbWriter w = { &bits, 0, 0 };
        uint8_t *raw = (uint8_t *)calloc(hunks, 12u);
        uint32_t *lengths = (uint32_t *)calloc(hunks, sizeof(uint32_t));
        uint8_t *types = (uint8_t *)calloc(hunks, 1u);
        uint64_t first_offs;
        uint64_t cur;
        uint8_t maphdr[16];
        assert(raw && lengths && types);
        for (uint32_t h = 0; h < hunks; h++) {
            const uint8_t *src = iso + (size_t)h * CHD_HUNK;
            size_t before = payload.len;
            types[h] = 4; /* COMPRESSION_NONE */
            if (map == CHD_MAP_COMPRESSED_HUFF) {
                if (huff_encode(&payload, src, CHD_HUNK)) types[h] = 0; /* codec 0, huff */
            } else if (h % 2u == 0u) {
                deflate_fixed(&payload, src, CHD_HUNK);
                /* A compressed hunk must be smaller than a hunk; one that
                   did not shrink is stored, as chdman does. */
                if (payload.len - before < CHD_HUNK) {
                    types[h] = 0; /* COMPRESSION_TYPE_0: codec 0, zlib */
                } else {
                    payload.len = before;
                }
            }
            if (types[h] == 4) buf_put(&payload, src, CHD_HUNK);
            lengths[h] = (uint32_t)(payload.len - before);
        }
        /* Huffman tree for the 16 type symbols, 4 bits per entry: symbols 0
           and 4 get one-bit codes (0 and 1); a literal 1 is escaped as 1,1. */
        for (uint32_t s = 0; s < 16u; s++) {
            if (s == 0u || s == 4u) {
                msb_put(&w, 1, 4);
                msb_put(&w, 1, 4);
            } else {
                msb_put(&w, 0, 4);
            }
        }
        for (uint32_t h = 0; h < hunks; h++) msb_put(&w, types[h] == 0 ? 0u : 1u, 1);
        first_offs = 0; /* fixed below once the map size is known */
        for (uint32_t h = 0; h < hunks; h++) {
            uint16_t crc = crc16_ccitt(iso + (size_t)h * CHD_HUNK, CHD_HUNK);
            if (types[h] == 0) msb_put(&w, lengths[h], 16);
            msb_put(&w, crc, 16);
        }
        msb_flush(&w);
        first_offs = map_off + 16u + bits.len + 64u; /* a gap before the hunks */
        cur = first_offs;
        for (uint32_t h = 0; h < hunks; h++) {
            uint8_t *e = raw + (size_t)h * 12u;
            uint32_t len = lengths[h]; /* a NONE hunk records the hunk size */
            e[0] = types[h];
            e[1] = (uint8_t)(len >> 16);
            e[2] = (uint8_t)(len >> 8);
            e[3] = (uint8_t)len;
            for (int b = 0; b < 6; b++) e[4 + b] = (uint8_t)(cur >> (8 * (5 - b)));
            put_be16(e + 10, crc16_ccitt(iso + (size_t)h * CHD_HUNK, CHD_HUNK));
            cur += lengths[h];
        }
        put_be32(maphdr, (uint32_t)bits.len);
        for (int b = 0; b < 6; b++) maphdr[4 + b] = (uint8_t)(first_offs >> (8 * (5 - b)));
        put_be16(maphdr + 10, crc16_ccitt(raw, (size_t)hunks * 12u));
        maphdr[12] = 16; /* lengthbits */
        maphdr[13] = 0;  /* selfbits */
        maphdr[14] = 0;  /* parentbits */
        maphdr[15] = 0;
        buf_put(out, maphdr, sizeof(maphdr));
        buf_put(out, bits.data, bits.len);
        buf_zero(out, 64u);
        assert(out->len == first_offs);
        buf_put(out, payload.data, payload.len);
        free(payload.data);
        free(bits.data);
        free(raw);
        free(lengths);
        free(types);
    }
}

/* ---- callbacks ---------------------------------------------------------------- */

typedef struct {
    uint64_t last_done;
    uint64_t total;
    int calls;
    bool monotonic;
    int cancel_after;
} Progress;

static void on_progress(uint64_t done, uint64_t total, void *user) {
    Progress *p = (Progress *)user;
    if (done < p->last_done) p->monotonic = false;
    p->last_done = done;
    p->total = total;
    p->calls++;
}

static bool on_cancel(void *user) {
    Progress *p = (Progress *)user;
    return p->cancel_after >= 0 && p->calls > p->cancel_after;
}

/* ---- tests ---------------------------------------------------------------------- */

static void expect_expands(const char *label, const Buf *image, const uint8_t *iso, size_t iso_len) {
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    char part[NATIVE_TEST_PATH_MAX + 8];
    char name[64];
    NkDiscExpandStatus status;
    Progress progress = { 0, 0, 0, true, -1 };
    NkDiscExpandCallbacks callbacks = { on_progress, on_cancel, &progress };
    uint64_t bytes = 0;
    NkDiscFormat format;
    uint64_t probed = 0;
    snprintf(name, sizeof(name), "%s.img", label);
    path_in(src, sizeof(src), name);
    snprintf(name, sizeof(name), "%s.iso", label);
    path_in(dst, sizeof(dst), name);
    write_bytes(src, image->data, image->len);
    if (!nk_disc_expanded_size(src, &format, &probed, &status)) {
        fprintf(stderr, "%s: %s: %s\n", label, status.code, status.message);
        CHECK(false);
    }
    CHECK(probed == iso_len);
    if (!nk_disc_expand_file(src, dst, &callbacks, &bytes, &status)) {
        fprintf(stderr, "%s: %s: %s\n", label, status.code, status.message);
        CHECK(false);
    }
    CHECK(bytes == iso_len);
    CHECK(file_equals(dst, iso, iso_len));
    CHECK(progress.monotonic && progress.last_done == iso_len && progress.total == iso_len);
    snprintf(part, sizeof(part), "%s.part", dst);
    CHECK(nk_platform_path_missing(part));
    printf("PASS expand %s (%s, %zu -> %zu bytes)\n", label,
           nk_disc_format_extension(format), image->len, iso_len);
}

static void expect_refused(const char *label, const uint8_t *data, size_t len, const char *code) {
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    char part[NATIVE_TEST_PATH_MAX + 8];
    char name[64];
    NkDiscExpandStatus status;
    uint64_t bytes = 7;
    snprintf(name, sizeof(name), "bad-%s.img", label);
    path_in(src, sizeof(src), name);
    snprintf(name, sizeof(name), "bad-%s.iso", label);
    path_in(dst, sizeof(dst), name);
    write_bytes(src, data, len);
    CHECK(!nk_disc_expand_file(src, dst, NULL, &bytes, &status));
    if (strcmp(status.code, code) != 0) {
        fprintf(stderr, "%s: expected %s, got %s: %s\n", label, code, status.code, status.message);
        CHECK(false);
    }
    CHECK(status.message[0] != '\0');
    CHECK(bytes == 0);
    CHECK(nk_platform_path_missing(dst));
    snprintf(part, sizeof(part), "%s.part", dst);
    CHECK(nk_platform_path_missing(part));
    printf("PASS refuse %s -> %s\n", label, code);
}

static void test_cso_zso_round_trips(void) {
    Buf image = { NULL, 0, 0 };
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    expect_expands("cso-v1", &image, g_iso, ISO_BYTES);
    build_ciso(&image, "CISO", 1, 2, g_iso, ISO_BYTES, cso_v1_kind);
    expect_expands("cso-v1-align2", &image, g_iso, ISO_BYTES);
    build_ciso(&image, "CISO", 2, 0, g_iso, ISO_BYTES, cso_v2_kind);
    expect_expands("cso-v2", &image, g_iso, ISO_BYTES);
    build_ciso(&image, "ZISO", 1, 0, g_iso, ISO_BYTES, zso_kind);
    expect_expands("zso", &image, g_iso, ISO_BYTES);
    build_ciso(&image, "ZISO", 1, 3, g_iso, ISO_BYTES, zso_kind);
    expect_expands("zso-align3", &image, g_iso, ISO_BYTES);
    free(image.data);
}

static void test_chd_round_trips(void) {
    Buf image = { NULL, 0, 0 };
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    expect_expands("chd-uncompressed-map", &image, g_iso, ISO_BYTES);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    expect_expands("chd-zlib", &image, g_iso, ISO_BYTES);
    {
        int huff_before = g_huff_hunks;
        build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED_HUFF, CHD_TAG('D', 'V', 'D', ' '));
        CHECK(g_huff_hunks > huff_before); /* the image has HUFF-coded hunks */
        expect_expands("chd-huff", &image, g_iso, ISO_BYTES);
    }
    free(image.data);
}

static void test_malformed_refused(void) {
    Buf image = { NULL, 0, 0 };
    uint8_t *copy;

    /* Truncated index: 64 blocks named, the file ends after 4 entries. */
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    expect_refused("cso-truncated-index", image.data, 24u + 16u, NK_DISC_TRUNCATED);
    expect_refused("cso-truncated-header", image.data, 20u, NK_DISC_TRUNCATED);

    /* A block offset past the end of the file. */
    copy = (uint8_t *)malloc(image.len);
    assert(copy);
    memcpy(copy, image.data, image.len);
    put_le32(copy + 24u + 10u * 4u, (uint32_t)image.len + 4096u);
    expect_refused("cso-offset-past-end", copy, image.len, NK_DISC_INDEX_INVALID);

    /* Offsets going backwards. */
    memcpy(copy, image.data, image.len);
    put_le32(copy + 24u + 11u * 4u, 30u);
    expect_refused("cso-offset-backwards", copy, image.len, NK_DISC_INDEX_INVALID);

    /* A file that ends inside its last block. */
    expect_refused("cso-truncated-data", image.data, image.len - 100u, NK_DISC_INDEX_INVALID);

    /* Size overflow and sizes no disc has. */
    memcpy(copy, image.data, image.len);
    put_le64(copy + 8, UINT64_MAX - 1023u);
    expect_refused("cso-size-overflow", copy, image.len, NK_DISC_SIZE_INVALID);
    put_le64(copy + 8, NK_DISC_MAX_EXPANDED_BYTES + SECTOR);
    expect_refused("cso-size-too-large", copy, image.len, NK_DISC_SIZE_INVALID);
    put_le64(copy + 8, ISO_BYTES - 1u);
    expect_refused("cso-size-not-sectors", copy, image.len, NK_DISC_SIZE_INVALID);
    put_le64(copy + 8, 0);
    expect_refused("cso-size-zero", copy, image.len, NK_DISC_SIZE_INVALID);

    /* Version, header size, block size and alignment. */
    memcpy(copy, image.data, image.len);
    copy[20] = 3;
    expect_refused("cso-version-3", copy, image.len, NK_DISC_VERSION_UNSUPPORTED);
    memcpy(copy, image.data, image.len);
    put_le32(copy + 4, 32u);
    expect_refused("cso-header-size", copy, image.len, NK_DISC_HEADER_INVALID);
    memcpy(copy, image.data, image.len);
    put_le32(copy + 16, 3000u);
    expect_refused("cso-block-size", copy, image.len, NK_DISC_HEADER_INVALID);
    memcpy(copy, image.data, image.len);
    copy[21] = 31;
    expect_refused("cso-align", copy, image.len, NK_DISC_HEADER_INVALID);

    /* A DEFLATE block whose data is damaged (block 0 is fixed-Huffman). */
    memcpy(copy, image.data, image.len);
    {
        uint32_t first = (uint32_t)(copy[24] | (copy[25] << 8) | (copy[26] << 16));
        copy[first] = 0x07; /* BFINAL=1, BTYPE=11: reserved */
    }
    expect_refused("cso-bad-deflate", copy, image.len, NK_DISC_BLOCK_CORRUPT);
    free(copy);

    /* ZSO: wrong version, and an LZ4 match pointing before the block. */
    build_ciso(&image, "ZISO", 1, 0, g_iso, ISO_BYTES, zso_kind);
    copy = (uint8_t *)malloc(image.len);
    assert(copy);
    memcpy(copy, image.data, image.len);
    copy[20] = 2;
    expect_refused("zso-version-2", copy, image.len, NK_DISC_VERSION_UNSUPPORTED);
    memcpy(copy, image.data, image.len);
    {
        uint32_t first = (uint32_t)(copy[24] | (copy[25] << 8) | (copy[26] << 16));
        copy[first] = 0x0F; /* no literals, then a match */
        copy[first + 1] = 0x05;
        copy[first + 2] = 0x00; /* offset 5 with nothing written yet */
    }
    expect_refused("zso-bad-offset", copy, image.len, NK_DISC_BLOCK_CORRUPT);
    free(copy);

    /* CHD: a CD-layout image, a header with nothing after it, and a build
       without the CHD reader. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('C', 'H', 'T', '2'));
    expect_refused("chd-cd", image.data, image.len, NK_DISC_CHD_CD_UNSUPPORTED);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('G', 'D', 'D', 'D'));
    expect_refused("chd-hard-disk", image.data, image.len, NK_DISC_CHD_UNSUPPORTED);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    expect_refused("chd-truncated", image.data, 124u, NK_DISC_CHD_INVALID);
    nk_disc_set_chd_backend(NULL);
    expect_refused("chd-no-backend", image.data, image.len, NK_DISC_CHD_UNAVAILABLE);
    nk_disc_chd_register();

    /* A plain ISO is not a compressed image. */
    expect_refused("plain-iso", g_iso, ISO_BYTES, NK_DISC_NOT_COMPRESSED);
    free(image.data);
}

/* libchdr LOCAL DELTA (third_party/libchdr/PROVENANCE.md): a Huffman decoder
   that is reused across hunks (the HUFF codec's) imports a malformed tree, a
   single one-bit code, that leaves half the lookup table unwritten. Every gap
   decodes as the bounded placeholder (symbol 0, one bit), not as whatever the
   previous hunk's tree, or uninitialised heap, left there. */
static void test_chd_huffman_gap_is_deterministic(void) {
    /* RLE-coded trees for 4 codes at most 2 bits, 3 bits per entry. */
    static const uint8_t full_tree[] = { 0x49, 0x20, 0x00, 0x00 };  /* lengths 2,2,2,2 */
    static const uint8_t gap_tree[] = { 0x24, 0x00, 0x00, 0x00 };   /* lengths 1,0,0,0 */
    static const uint8_t data[] = { 0xC0, 0x00, 0x00, 0x00 };       /* window 0b11 */
    struct huffman_decoder *decoder = create_huffman_decoder(4, 2);
    struct bitstream *bits;
    CHECK(decoder != NULL);

    bits = create_bitstream(full_tree, sizeof(full_tree));
    CHECK(bits != NULL);
    CHECK(huffman_import_tree_rle(decoder, bits) == HUFFERR_NONE);
    free(bits);
    bits = create_bitstream(data, sizeof(data));
    CHECK(huffman_decode_one(decoder, bits) == 3u); /* the full tree owns 0b11 */
    free(bits);

    bits = create_bitstream(gap_tree, sizeof(gap_tree));
    CHECK(huffman_import_tree_rle(decoder, bits) == HUFFERR_NONE);
    free(bits);
    bits = create_bitstream(data, sizeof(data));
    CHECK(huffman_decode_one(decoder, bits) == 0u); /* not the stale symbol 3 */
    CHECK(bitstream_position_bits(bits) == 1u);     /* one bit consumed */
    CHECK(huffman_decode_one(decoder, bits) == 0u);
    free(bits);
    delete_huffman_decoder(decoder);
    printf("PASS CHD Huffman lookup gaps decode deterministically\n");
}

/* libchdr LOCAL DELTA: a zero-length FLAC hunk is refused before its
   endianness byte, which does not exist, is read. NULL stands for the empty
   buffer; the upstream order dereferences it. */
static void test_chd_flac_empty_hunk_refused(void) {
    flac_codec_data flac;
    uint8_t dest[CHD_HUNK];
    memset(&flac, 0, sizeof(flac));
    CHECK(flac_codec_init(&flac, CHD_HUNK) == CHDERR_NONE);
    CHECK(flac_codec_decompress(&flac, NULL, 0, dest, CHD_HUNK) == CHDERR_DECOMPRESSION_ERROR);
    flac_codec_free(&flac);
    printf("PASS CHD FLAC zero-length hunk refused\n");
}

/* MSB-first bit writer and the two FLAC checksums, for the crafted frame below. */
static void flac_put(uint8_t *buf, size_t *pos, uint32_t value, int nbits) {
    int i;
    for (i = nbits - 1; i >= 0; i--) {
        if ((value >> i) & 1u)
            buf[*pos >> 3] |= (uint8_t)(0x80u >> (*pos & 7u));
        (*pos)++;
    }
}

static uint8_t flac_crc8(const uint8_t *p, size_t n) {
    uint8_t crc = 0;
    size_t i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++)
            crc = (uint8_t)((crc & 0x80u) ? ((unsigned)crc << 1) ^ 0x07u : (unsigned)crc << 1);
    }
    return crc;
}

static uint16_t flac_crc16(const uint8_t *p, size_t n) {
    uint16_t crc = 0;
    size_t i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= (uint16_t)(p[i] << 8);
        for (b = 0; b < 8; b++)
            crc = (uint16_t)((crc & 0x8000u) ? ((unsigned)crc << 1) ^ 0x8005u : (unsigned)crc << 1);
    }
    return crc;
}

/* dr_flac LOCAL DELTA 2026-11-21 (dr_libs 2e7a192): a left/side stereo frame
   whose side subframe has 16 wasted bits. The s16 reader shifted that side
   channel's samples by 16 unused + 16 wasted = 32 bits, which C leaves
   undefined (UBSan stops there in `make disc-expand-ubsan`); dr_flac now
   decodes the frame as the left channel twice. The frame is 17 samples long,
   so the scalar tail after the SSE2/NEON groups of four takes that path too.
   Left is the constant 1000; side is the 1-bit constant -1 << 16. */
static void test_chd_flac_fully_wasted_side_channel(void) {
    enum { FRAMES = 17 };
    flac_codec_data flac;
    uint8_t src[64];
    uint8_t dest[FRAMES * 4];
    size_t pos = 8, header_end, frame_end;
    uint16_t crc;
    int i, ok = 1;

    memset(src, 0, sizeof(src));
    src[0] = 'L';                           /* little-endian output samples */
    flac_put(src, &pos, 0xFFF8u, 16);       /* frame sync, fixed block size */
    flac_put(src, &pos, 0x6u, 4);           /* block size: 8 bits, minus one, at the end */
    flac_put(src, &pos, 0x0u, 4);           /* sample rate from STREAMINFO */
    flac_put(src, &pos, 0x8u, 4);           /* left/side stereo */
    flac_put(src, &pos, 0x4u, 3);           /* 16 bits per sample */
    flac_put(src, &pos, 0u, 1);
    flac_put(src, &pos, 0u, 8);             /* frame number 0 */
    flac_put(src, &pos, FRAMES - 1u, 8);
    header_end = pos >> 3;
    flac_put(src, &pos, flac_crc8(src + 1, header_end - 1u), 8);
    flac_put(src, &pos, 0u, 1);             /* left: CONSTANT, no wasted bits */
    flac_put(src, &pos, 0u, 6);
    flac_put(src, &pos, 0u, 1);
    flac_put(src, &pos, 1000u, 16);
    flac_put(src, &pos, 0u, 1);             /* side: CONSTANT, 16 wasted bits */
    flac_put(src, &pos, 0u, 6);
    flac_put(src, &pos, 1u, 1);
    flac_put(src, &pos, 0u, 15);            /* unary k - 1 = 15 */
    flac_put(src, &pos, 1u, 1);
    flac_put(src, &pos, 1u, 1);             /* 17 - 16 = 1 bit: -1 */
    pos = (pos + 7u) & ~(size_t)7u;
    frame_end = pos >> 3;
    crc = flac_crc16(src + 1, frame_end - 1u);
    flac_put(src, &pos, crc, 16);

    memset(&flac, 0, sizeof(flac));
    memset(dest, 0xA5, sizeof(dest));
    CHECK(flac_codec_init(&flac, sizeof(dest)) == CHDERR_NONE);
    CHECK(flac_codec_decompress(&flac, src, (uint32_t)(pos >> 3), dest, sizeof(dest)) == CHDERR_NONE);
    for (i = 0; i < FRAMES * 2; i++) {
        int16_t sample = (int16_t)(uint16_t)(dest[i * 2] | (dest[i * 2 + 1] << 8));
        if (sample != 1000)
            ok = 0;
    }
    CHECK(ok);
    flac_codec_free(&flac);
    printf("PASS CHD FLAC side channel with 16 wasted bits decodes as left twice\n");
}

/* libchdr's HUFF codec under a failing allocator (libchdr LOCAL DELTA
   2026-11-20): a HUFF-coded CHD is opened and every hunk read through the
   production backend, failing the 1st, 2nd, ... malloc in turn until a run
   makes no further call. Upstream wrote through the unchecked results (the
   decoder's 128 KiB lookup table first) and crashed; each failure must now
   end the open or the read with the named out-of-memory status, and the run
   with no failure must read the bytes exactly. This test checks the status and
   the bytes, not leaks: no hosted job builds it with a sanitizer, and the
   change that added it was checked for leaks by hand under ASan/LSan. */
static void test_chd_huff_allocation_failures(void) {
#if !defined(NK_TEST_WRAP_MALLOC)
    printf("SKIP CHD huff codec under a failing allocator: built without NK_TEST_WRAP_MALLOC "
           "(a linker with -Wl,--wrap=malloc)\n");
#else
    Buf image = { NULL, 0, 0 };
    char path[NATIVE_TEST_PATH_MAX];
    const NkDiscChdBackend *backend = nk_disc_chd_libchdr_backend();
    uint8_t *hunk = (uint8_t *)malloc(CHD_HUNK);
    const uint32_t hunks = ISO_BYTES / CHD_HUNK;
    bool lookup_failed = false;
    long n;
    CHECK(hunk != NULL);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED_HUFF, CHD_TAG('D', 'V', 'D', ' '));
    path_in(path, sizeof(path), "chd-huff-alloc.img");
    write_bytes(path, image.data, image.len);
    for (n = 0;; n++) {
        NkDiscExpandStatus status;
        void *handle = NULL;
        uint64_t logical = 0;
        uint32_t hunk_bytes = 0;
        uint8_t sha1[NK_DISC_SHA1_BYTES];
        bool ok;
        bool injected;
        memset(&status, 0, sizeof(status));
        s_malloc_failed_size = 0;
        s_malloc_fail_at = n;
        ok = backend->open(path, &handle, &logical, &hunk_bytes, sha1, &status);
        for (uint32_t h = 0; ok && h < hunks; h++) {
            ok = backend->read_hunk(handle, h, hunk, &status);
            if (ok) CHECK(memcmp(hunk, g_iso + (size_t)h * CHD_HUNK, CHD_HUNK) == 0);
        }
        if (handle) backend->close(handle);
        injected = s_malloc_fail_at < 0;
        s_malloc_fail_at = -1;
        if (!injected) {
            CHECK(ok); /* no call was failed: the image reads whole */
            break;
        }
        if (s_malloc_failed_size == (sizeof(lookup_value) << 16)) lookup_failed = true;
        if (ok) continue; /* an allocation the reader can do without */
        if (strcmp(status.code, NK_DISC_INTERNAL) != 0) {
            fprintf(stderr, "malloc #%ld (%zu bytes) failed: %s: %s\n", n + 1,
                    s_malloc_failed_size, status.code, status.message);
            CHECK(false);
        }
        CHECK(strstr(status.message, "not enough memory") != NULL &&
              strstr(status.message, "Close other apps and try again.") != NULL);
    }
    CHECK(lookup_failed); /* the HUFF decoder's lookup table was among them */
    printf("PASS CHD huff codec under a failing allocator (%ld allocations, each failed once)\n", n);
    free(hunk);
    free(image.data);
#endif
}

static void test_cancel_removes_partial(void) {
    Buf image = { NULL, 0, 0 };
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    char part[NATIVE_TEST_PATH_MAX + 8];
    NkDiscExpandStatus status;
    /* Progress reports every MiB; the image is smaller, so cancel on the
       first report after the start. */
    Progress progress = { 0, 0, 0, true, 1 };
    NkDiscExpandCallbacks callbacks = { on_progress, on_cancel, &progress };
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    path_in(src, sizeof(src), "cancel.cso");
    path_in(dst, sizeof(dst), "cancel.iso");
    write_bytes(src, image.data, image.len);
    CHECK(!nk_disc_expand_file(src, dst, &callbacks, NULL, &status));
    CHECK(strcmp(status.code, NK_DISC_CANCELLED) == 0);
    CHECK(nk_platform_path_missing(dst));
    snprintf(part, sizeof(part), "%s.part", dst);
    CHECK(nk_platform_path_missing(part));
    free(image.data);
    printf("PASS cancel removes the partial image\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* #5900: a program opens the finished image as the last block is written, and lets nobody rename it. */
typedef struct {
    char part[NATIVE_TEST_PATH_MAX + 8];
    DWORD ms;
    HANDLE file, thread;
} HeldImage;

static DWORD WINAPI held_image_release(LPVOID context) {
    HeldImage *held = (HeldImage *)context;
    Sleep(held->ms);
    return CloseHandle(held->file) ? 0u : 1u;
}

static void held_image_progress(uint64_t done, uint64_t total, void *user) {
    HeldImage *held = (HeldImage *)user;
    if (done < total || held->thread) return;
    held->file = CreateFileA(held->part, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
    CHECK(held->file != INVALID_HANDLE_VALUE);
    held->thread = CreateThread(NULL, 0, held_image_release, held, 0, NULL);
    CHECK(held->thread != NULL);
}

static void test_held_image_takes_its_place(void) {
    Buf image = { NULL, 0, 0 };
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    NkDiscExpandStatus status;
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    path_in(src, sizeof(src), "held.cso");
    path_in(dst, sizeof(dst), "held.iso");
    write_bytes(src, image.data, image.len);
    free(image.data);
    for (int moment = 0; moment < 2; ++moment) {
        HeldImage held;
        NkDiscExpandCallbacks callbacks = { held_image_progress, NULL, &held };
        memset(&held, 0, sizeof(held));
        held.ms = moment ? 1000u : 6000u;
        snprintf(held.part, sizeof(held.part), "%s.part", dst);
        const bool ok = nk_disc_expand_file(src, dst, &callbacks, NULL, &status);
        CHECK(held.thread && WaitForSingleObject(held.thread, INFINITE) == WAIT_OBJECT_0);
        CHECK(CloseHandle(held.thread));
        CHECK(ok == (moment != 0));
        if (moment) {
            CHECK(file_equals(dst, g_iso, ISO_BYTES) && nk_platform_path_missing(held.part));
        } else {
            CHECK(strcmp(status.code, NK_DISC_WRITE_FAILED) == 0 && nk_platform_path_missing(dst));
        }
    }
    printf("PASS an image a program holds for a moment takes its place, one held for good is refused\n");
}
#endif

static void test_import_and_reuse(void) {
    Buf image = { NULL, 0, 0 };
    char src[NATIVE_TEST_PATH_MAX];
    char root[NATIVE_TEST_PATH_MAX];
    char expected[NATIVE_TEST_PATH_MAX + 64];
    char sep = nk_platform_path_separator();
    NkDiscImport result;
    NkDiscExpandStatus status;
    NkIsoMetadata meta;
    path_in(root, sizeof(root), "data-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(src, sizeof(src), "import.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);

    /* A compressed image is named by nk_iso_inspect, never read as ISO9660. */
    memset(&meta, 0, sizeof(meta));
    CHECK(nk_iso_inspect(src, &meta) != NK_OK);
    CHECK(strcmp(meta.boundary_code, "DISC_IMAGE_NOT_EXPANDED") == 0);

    /* The probe reads the header only: no identity, never a reuse. */
    CHECK(nk_disc_import_probe(src, root, &result, &status));
    CHECK(!result.reused && result.format == NK_DISC_FORMAT_CSO);
    CHECK(result.expanded_bytes == ISO_BYTES && result.source_bytes == image.len);
    CHECK(result.identity[0] == '\0');

    if (!nk_disc_import(src, root, NULL, &result, &status)) {
        fprintf(stderr, "import: %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(!result.reused);
    /* The identity is the SHA-256 of the whole file, and the per-title name
       carries its start. */
    {
        char identity[NK_DISC_IDENTITY_CHARS + 1];
        uint64_t hashed = 0;
        CHECK(strlen(result.identity) == NK_DISC_IDENTITY_CHARS);
        CHECK(nk_disc_file_identity(src, NULL, identity, &hashed, &status));
        CHECK(strcmp(identity, result.identity) == 0 && hashed == image.len);
    }
    snprintf(expected, sizeof(expected), "%s%cdiscs%cTEST00042%cTEST00042.%.16s.cso.iso", root,
             sep, sep, sep, result.identity);
    CHECK(strcmp(result.disc_id, "TEST00042") == 0);
    CHECK(strcmp(result.iso_path, expected) == 0);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    memset(&meta, 0, sizeof(meta));
    CHECK(nk_iso_inspect(result.iso_path, &meta) == NK_OK);
    CHECK(strcmp(meta.disc_id, "TEST00042") == 0 && meta.has_psp_game_folder);

    /* Disc verification reads the expansion the import made (nk_disc_verify.h), so
       the compressed image gets the SHA-1, CRC-32 and size of the .iso it holds,
       never those of the compressed file. */
    {
        char plain[NATIVE_TEST_PATH_MAX];
        NkDiscVerification from_import, from_iso, from_compressed;
        path_in(plain, sizeof(plain), "import-plain.iso");
        write_bytes(plain, g_iso, ISO_BYTES);
        CHECK(nk_disc_verify_image(result.iso_path, root, NULL, result.disc_id, false, NULL,
                                   &from_import));
        CHECK(nk_disc_verify_image(plain, root, NULL, "TEST00042", false, NULL, &from_iso));
        CHECK(nk_disc_verify_image(src, root, NULL, "TEST00042", false, NULL, &from_compressed));
        CHECK(from_import.result == NK_DISC_VERIFY_HASHED);
        CHECK(from_import.digest.size_bytes == ISO_BYTES);
        CHECK(strcmp(from_import.digest.sha1, from_iso.digest.sha1) == 0);
        CHECK(strcmp(from_import.digest.crc32, from_iso.digest.crc32) == 0);
        CHECK(from_iso.digest.size_bytes == ISO_BYTES);
        CHECK(strcmp(from_import.digest.sha1, from_compressed.digest.sha1) != 0);
        CHECK(from_compressed.digest.size_bytes == image.len);
    }

    /* The same unchanged file again: reused, nothing written. */
    CHECK(nk_disc_import(src, root, NULL, &result, &status));
    CHECK(result.reused);
    CHECK(strcmp(result.iso_path, expected) == 0);

    /* An expansion whose size changed on the drive is not reused. Only the
       size is checked: a change that keeps the size is not seen by the probe. */
    {
        FILE *f = nk_fopen_utf8(expected, "ab");
        assert(f);
        fputc(0, f);
        fclose(f);
    }
    CHECK(nk_disc_import(src, root, NULL, &result, &status));
    CHECK(!result.reused && file_equals(result.iso_path, g_iso, ISO_BYTES));

    /* A different file (a ZSO of the same disc) gets its own expansion. */
    path_in(src, sizeof(src), "import.zso");
    build_ciso(&image, "ZISO", 1, 0, g_iso, ISO_BYTES, zso_kind);
    write_bytes(src, image.data, image.len);
    CHECK(nk_disc_import(src, root, NULL, &result, &status));
    CHECK(!result.reused && strstr(result.iso_path, "TEST00042.") != NULL &&
          strstr(result.iso_path, ".zso.iso") != NULL);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));

    /* A CHD imports the same way. */
    path_in(src, sizeof(src), "import.chd");
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    write_bytes(src, image.data, image.len);
    CHECK(nk_disc_import(src, root, NULL, &result, &status));
    CHECK(!result.reused && strstr(result.iso_path, "TEST00042.") != NULL &&
          strstr(result.iso_path, ".chd.iso") != NULL);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(nk_disc_import(src, root, NULL, &result, &status) && result.reused);

    /* A compressed image of something that is not a PSP game is refused, and
       nothing of it is kept. */
    path_in(src, sizeof(src), "not-psp.cso");
    build_ciso(&image, "CISO", 1, 0, g_other_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);
    CHECK(!nk_disc_import(src, root, NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_NOT_PSP) == 0);
    {
        char staged[NATIVE_TEST_PATH_MAX + 96];
        CHECK(strlen(result.identity) == NK_DISC_IDENTITY_CHARS);
        snprintf(staged, sizeof(staged), "%s%cdiscs%cexpanded%c%s.iso", root, sep, sep, sep,
                 result.identity);
        CHECK(nk_platform_path_missing(staged));
    }
    free(image.data);
    printf("PASS import, reuse and per-title placement\n");
}

/* An import of src into a fresh data folder root is refused with code, and leaves nothing
   of itself: no discs folder, and (with the release wrapped) its lock file was already gone
   when the import let the lock go. A lock file deleted after the release could be the one
   a second import locked meanwhile, so a third would lock a new file of the same name while
   the second still holds the old one (#3183 review). */
static void expect_refusal_leaves_nothing(const char *src, const char *root, const char *expect,
                                          const char *code) {
    char discs[NATIVE_TEST_PATH_MAX + 16];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    char lock_path[NATIVE_TEST_PATH_MAX + 128];
    char sep = nk_platform_path_separator();
    NkDiscImport result;
    NkDiscExpandStatus status;
    snprintf(discs, sizeof(discs), "%s%cdiscs", root, sep);
    CHECK(nk_platform_path_missing(discs));
    CHECK(nk_disc_file_identity(src, NULL, identity, NULL, &status));
    snprintf(lock_path, sizeof(lock_path), "%s%cexpanded%c%s.lock", discs, sep, sep, identity);
#if defined(NK_TEST_WRAP_LOCK_RELEASE)
    s_lock_watch = lock_path;
    s_lock_watch_releases = 0;
    s_lock_watch_present = 0;
#endif
    CHECK(!nk_disc_import_expecting(src, root, NULL, 0, expect, NULL, &result, &status));
#if defined(NK_TEST_WRAP_LOCK_RELEASE)
    s_lock_watch = NULL;
    CHECK(s_lock_watch_releases == 1);
    CHECK(s_lock_watch_present == 0);
#endif
    if (strcmp(status.code, code) != 0) {
        fprintf(stderr, "refusal: expected %s, got %s: %s\n", code, status.code, status.message);
        CHECK(false);
    }
    CHECK(result.iso_path[0] == '\0');
    CHECK(nk_platform_path_missing(lock_path));
    CHECK(nk_platform_path_missing(discs));
}

/* nk_disc_import_expecting (--prepare --expect-disc, #3183): a compressed image of another
   disc is refused as NK_DISC_WRONG_DISC, naming the disc it is, and leaves nothing in a
   fresh data folder: no expansion, ref, lock or discs folder. The disc asked for, written
   as a user may write it, imports; an image recorded earlier is refused again untouched. */
static void test_import_expecting_a_disc(void) {
    Buf image = { NULL, 0, 0 };
    char src[NATIVE_TEST_PATH_MAX];
    char root[NATIVE_TEST_PATH_MAX];
    char discs[NATIVE_TEST_PATH_MAX + 16];
    char kept[NATIVE_TEST_PATH_MAX + 64];
    char sep = nk_platform_path_separator();
    NkDiscImport result;
    NkDiscExpandStatus status;
    path_in(root, sizeof(root), "expect-root");
    CHECK(nk_platform_mkdir_p(root));
    snprintf(discs, sizeof(discs), "%s%cdiscs", root, sep);
    path_in(src, sizeof(src), "expect.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);

    expect_refusal_leaves_nothing(src, root, "UCUS98701", NK_DISC_WRONG_DISC);
    CHECK(!nk_disc_import_expecting(src, root, NULL, 0, "UCUS98701", NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_WRONG_DISC) == 0);
    CHECK(strstr(status.message, "TEST00042") != NULL &&
          strstr(status.message, "not UCUS98701") != NULL);
    CHECK(result.iso_path[0] == '\0');
    CHECK(nk_platform_path_missing(discs));

    /* An image that is no PSP game is refused the same way, with or without a disc asked
       for: nothing of the import is left (#3183 review). */
    path_in(src, sizeof(src), "expect-not-psp.cso");
    build_ciso(&image, "CISO", 1, 0, g_other_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);
    expect_refusal_leaves_nothing(src, root, NULL, NK_DISC_NOT_PSP);
    expect_refusal_leaves_nothing(src, root, "UCUS98701", NK_DISC_NOT_PSP);
    /* ... and so is one whose PARAM.SFO names no retail disc ID (same length, so the
       record's size still fits): with no program to know the disc by, what it expands to
       is no readable disc image (DISC_IMAGE_EXPANDED_INVALID, any failure's cleanup). */
    {
        static uint8_t no_id[ISO_BYTES];
        static uint8_t valid_sfo[SECTOR];
        memcpy(no_id, g_iso, ISO_BYTES);
        CHECK(build_sfo(no_id + 20u * SECTOR, "TEST0004X") == build_sfo(valid_sfo, "TEST00042"));
        path_in(src, sizeof(src), "expect-no-id.cso");
        build_ciso(&image, "CISO", 1, 0, no_id, ISO_BYTES, cso_v1_kind);
        write_bytes(src, image.data, image.len);
        expect_refusal_leaves_nothing(src, root, NULL, "DISC_IMAGE_EXPANDED_INVALID");
        expect_refusal_leaves_nothing(src, root, "UCUS98701", "DISC_IMAGE_EXPANDED_INVALID");
    }
    /* ... and one with a PSP_GAME folder but no PARAM.SFO: a readable PSP disc image that
       names no disc ID at all, so the import stops at its own ID check
       (DISC_IMAGE_ID_MISSING, #3299) and leaves nothing behind. The SFO's record is
       renamed (same length) and its sector cleared, so no ID is left in the image. */
    {
        static uint8_t no_sfo[ISO_BYTES];
        uint8_t *game = no_sfo + 19u * SECTOR;
        uint8_t *name = NULL;
        memcpy(no_sfo, g_iso, ISO_BYTES);
        for (size_t i = 0; i + 11u <= SECTOR; i++) {
            if (memcmp(game + i, "PARAM.SFO;1", 11) == 0) {
                name = game + i;
                break;
            }
        }
        CHECK(name != NULL);
        if (name) memcpy(name, "README.TXT;", 11);
        memset(no_sfo + 20u * SECTOR, 0, SECTOR);
        path_in(src, sizeof(src), "expect-no-sfo.cso");
        build_ciso(&image, "CISO", 1, 0, no_sfo, ISO_BYTES, cso_v1_kind);
        write_bytes(src, image.data, image.len);
        expect_refusal_leaves_nothing(src, root, NULL, NK_DISC_ID_MISSING);
        expect_refusal_leaves_nothing(src, root, "UCUS98701", NK_DISC_ID_MISSING);
    }
    path_in(src, sizeof(src), "expect.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);

    /* The disc asked for, as "test-00042": imported as nk_disc_import would. */
    CHECK(nk_disc_import_expecting(src, root, NULL, 0, "test-00042", NULL, &result, &status));
    CHECK(!result.reused && strcmp(result.disc_id, "TEST00042") == 0);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    snprintf(kept, sizeof(kept), "%s", result.iso_path);

    /* Recorded now: another disc is still refused, and the recorded image stays. */
    CHECK(!nk_disc_import_expecting(src, root, NULL, 0, "UCUS98701", NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_WRONG_DISC) == 0);
    CHECK(file_equals(kept, g_iso, ISO_BYTES));
    CHECK(nk_disc_import_expecting(src, root, NULL, 0, NULL, NULL, &result, &status) &&
          result.reused && strcmp(result.iso_path, kept) == 0);
    free(image.data);
#if !defined(NK_TEST_WRAP_LOCK_RELEASE)
    printf("SKIP lock file deleted before its release (needs -Wl,--wrap)\n");
#endif
    printf("PASS import expecting a disc refuses another one, leaving nothing\n");
}

static void make_sampled_record(const char *root, const char *src, const NkDiscImport *import,
                                bool unnamed, char *legacy_iso, size_t legacy_size);
static bool line_equals(const char *path, const char *expected);
static BlockKind stored_kind(uint32_t block);

/* A record an earlier build wrote under the sampled fingerprint, for this very file, is
   still another disc's: an import expecting a disc is refused as NK_DISC_WRONG_DISC and
   the record is left as it was (no upgrade to the identity), while the disc it holds is
   found again when asked for. */
static void test_import_expecting_a_disc_over_a_sampled_record(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char src[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char identity_ref[NATIVE_TEST_PATH_MAX + 128];
    char sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char sep = nk_platform_path_separator();
    NkDiscImport result;
    NkDiscExpandStatus status;
    path_in(root, sizeof(root), "expect-sampled-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(src, sizeof(src), "expect-sampled.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, stored_kind);
    write_bytes(src, image.data, image.len);
    stamp_write_time(src);
    CHECK(nk_disc_legacy_fingerprint(src, NK_DISC_FORMAT_CSO, sample, &status));
    CHECK(nk_disc_import(src, root, NULL, &result, &status) && !result.reused);
    snprintf(identity_ref, sizeof(identity_ref), "%s%cdiscs%cexpanded%c%s.ref", root, sep, sep,
             sep, result.identity);
    make_sampled_record(root, src, &result, false, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);

    CHECK(!nk_disc_import_expecting(src, root, NULL, 0, "UCUS98701", NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_WRONG_DISC) == 0);
    CHECK(strstr(status.message, "TEST00042") != NULL &&
          strstr(status.message, "not UCUS98701") != NULL);
    CHECK(result.iso_path[0] == '\0');
    CHECK(file_equals(legacy_iso, g_iso, ISO_BYTES));
    CHECK(line_equals(legacy_sidecar, sample));
    CHECK(nk_platform_path_missing(identity_ref));

    CHECK(nk_disc_import_expecting(src, root, NULL, 0, "TEST00042", NULL, &result, &status));
    CHECK(result.reused && strcmp(result.iso_path, legacy_iso) == 0);
    CHECK(!nk_platform_path_missing(identity_ref));
    free(image.data);
    printf("PASS import expecting a disc over a sampled record refuses another one\n");
}

/* The SHA-1 a CHD header records for its data (offset 64 in a v5 header). */
static void chd_set_raw_sha1(Buf *image, const uint8_t *iso, size_t iso_len) {
    SHA_CTX ctx;
    SHAInit(&ctx);
    SHAUpdate(&ctx, (BYTE *)iso, (int)iso_len);
    SHAFinal(image->data + 64, &ctx);
}

/* A damaged metadata chain is a damaged image, not "not a DVD image". */
static void test_chd_damaged_metadata(void) {
    Buf image = { NULL, 0, 0 };
    /* A hard-disk tag whose entry links back to itself: every search for a
       tag it does not hold runs round the cycle until libchdr gives up. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('G', 'D', 'D', 'D'));
    put_be64(image.data + 124u + 8u, 124u);
    expect_refused("chd-metadata-cycle", image.data, image.len, NK_DISC_CHD_INVALID);
    free(image.data);
}

/* An uncompressed CHD hunk carries no CRC; the header's SHA-1 of the data
   is what finds a damaged one. */
static void test_chd_raw_sha1(void) {
    Buf image = { NULL, 0, 0 };
    size_t map_off = 0;
    size_t data_off;
    uint32_t entry;
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    chd_set_raw_sha1(&image, g_iso, ISO_BYTES);
    expect_expands("chd-uncompressed-sha1", &image, g_iso, ISO_BYTES);
    /* Flip one byte of hunk 12 (sectors 24 and 25, in DATA.BIN) where it is
       stored: its map entry names the place. */
    for (int b = 0; b < 8; b++) map_off = (map_off << 8) | image.data[40 + b];
    map_off += 12u * 4u;
    entry = ((uint32_t)image.data[map_off] << 24) | ((uint32_t)image.data[map_off + 1] << 16) |
            ((uint32_t)image.data[map_off + 2] << 8) | (uint32_t)image.data[map_off + 3];
    CHECK(entry != 0u);
    data_off = (size_t)entry * CHD_HUNK + 100u;
    CHECK(data_off < image.len);
    image.data[data_off] ^= 0x5Au;
    expect_refused("chd-uncompressed-flipped", image.data, image.len, NK_DISC_BLOCK_CORRUPT);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    chd_set_raw_sha1(&image, g_iso, ISO_BYTES);
    expect_expands("chd-zlib-sha1", &image, g_iso, ISO_BYTES);
    free(image.data);
}

/* Header fields no PSP disc has are refused from the header alone, before
   libchdr's open allocates for them: these files end right after the header,
   so the full open would only report them as damaged. */
static void test_chd_header_caps(void) {
    Buf image = { NULL, 0, 0 };
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    put_be64(image.data + 32, 8ull * 1024u * 1024u * 1024u);
    expect_refused("chd-header-size", image.data, 124u, NK_DISC_SIZE_INVALID);
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    put_be32(image.data + 56, 32u * 1024u * 1024u);
    expect_refused("chd-header-hunk", image.data, 124u, NK_DISC_CHD_UNSUPPORTED);
    free(image.data);
}

/* An intact CHD whose codec this libchdr lacks is unsupported, not damaged. */
static void test_chd_unknown_codec(void) {
    Buf image = { NULL, 0, 0 };
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    put_be32(image.data + 16, CHD_TAG('n', 'k', 'x', 'x'));
    expect_refused("chd-unknown-codec", image.data, image.len, NK_DISC_CHD_UNSUPPORTED);
    free(image.data);
}

/* #4886: a CHD refusal and a failed create end with what the player can do. Failing
   before: they said what Nakagawa can't read, or that the file could not be made, and
   stopped. */
static void expect_refused_step(const char *label, const uint8_t *data, size_t len,
                                const char *code, const char *step) {
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    char name[64];
    NkDiscExpandStatus status;
    uint64_t bytes = 0;
    snprintf(name, sizeof(name), "step-%s.img", label);
    path_in(src, sizeof(src), name);
    snprintf(name, sizeof(name), "step-%s.iso", label);
    path_in(dst, sizeof(dst), name);
    write_bytes(src, data, len);
    CHECK(!nk_disc_expand_file(src, dst, NULL, &bytes, &status));
    if (strcmp(status.code, code) != 0 || strstr(status.message, step) == NULL) {
        fprintf(stderr, "%s: expected %s naming \"%s\", got %s: %s\n", label, code, step,
                status.code, status.message);
        CHECK(false);
    }
    printf("PASS refuse %s -> %s with a step\n", label, code);
}

static void test_refusals_name_a_step(void) {
    Buf image = { NULL, 0, 0 };
    char src[NATIVE_TEST_PATH_MAX];
    char dst[NATIVE_TEST_PATH_MAX];
    NkDiscExpandStatus status;
    uint64_t bytes = 0;
    /* A parent-linked image: a parent SHA-1 in the v5 header. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    memset(image.data + 104, 0x5A, 20u);
    expect_refused_step("chd-parent", image.data, image.len, NK_DISC_CHD_UNSUPPORTED,
                        "Add a complete CHD image or the game's .iso instead.");
    /* A codec this libchdr lacks. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_COMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    put_be32(image.data + 16, CHD_TAG('n', 'k', 'x', 'x'));
    expect_refused_step("chd-codec", image.data, image.len, NK_DISC_CHD_UNSUPPORTED,
                        "Add the game's .iso instead.");
    /* A header version after the ones libchdr knows. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    put_be32(image.data + 12, 6u);
    expect_refused_step("chd-version", image.data, image.len, NK_DISC_CHD_UNSUPPORTED,
                        "format version Nakagawa can't read. Add the game's .iso instead.");
    /* The expanded image can't be made: a folder stands where its partial file goes. */
    build_chd(&image, g_iso, ISO_BYTES, CHD_MAP_UNCOMPRESSED, CHD_TAG('D', 'V', 'D', ' '));
    path_in(src, sizeof(src), "step-create.chd");
    path_in(dst, sizeof(dst), "step-create.iso.part");
    write_bytes(src, image.data, image.len);
    CHECK(nk_platform_mkdir_p(dst));
    path_in(dst, sizeof(dst), "step-create.iso");
    CHECK(!nk_disc_expand_file(src, dst, NULL, &bytes, &status));
    if (strcmp(status.code, NK_DISC_WRITE_FAILED) != 0 ||
        strstr(status.message, "Check that the drive has enough free space") == NULL) {
        fprintf(stderr, "step-create: got %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(nk_platform_path_missing(dst));
    path_in(dst, sizeof(dst), "step-create.iso.part");
    CHECK(nk_platform_remove_tree(dst, NULL));
    printf("PASS a failed create names a step\n");
    {
        /* An import whose folder can't be made, as a file has its place, and one whose data
           folder is too deep for the paths under it (#4886). */
        NkDiscImport result;
        char root[NATIVE_TEST_PATH_MAX];
        char in_the_way[NATIVE_TEST_PATH_MAX + 16];
        char deep[NK_MAX_PATH];
        path_in(root, sizeof(root), "step-root");
        CHECK(nk_platform_mkdir_p(root));
        snprintf(in_the_way, sizeof(in_the_way), "%s%cdiscs", root, nk_platform_path_separator());
        write_bytes(in_the_way, (const uint8_t *)"file", 4u);
        CHECK(!nk_disc_import(src, root, NULL, &result, &status));
        CHECK(strcmp(status.code, NK_DISC_WRITE_FAILED) == 0);
        CHECK(strstr(status.message, nk_disc_folder_step(nk_platform_host_kind())) != NULL);
        memset(deep, 'a', sizeof(deep));
        deep[sizeof(deep) - 8u] = '\0';
        CHECK(!nk_disc_import(src, deep, NULL, &result, &status));
        CHECK(strcmp(status.message, NK_DATA_FOLDER_PATH_LONG_TEXT) == 0);
        /* A phone has no folder to make writable. */
        CHECK(strstr(nk_disc_folder_step(NK_HOST_ANDROID), "folder") == NULL);
        CHECK(strstr(nk_disc_folder_step(NK_HOST_ANDROID), "free space") != NULL);
        printf("PASS a failed import folder names a step\n");
    }
    free(image.data);
}

/* Two different images of one disc ID (say a retail dump and a fan
   translation) keep two expansions: neither import replaces the other. The
   two files here have one write time, so what keeps them apart is their
   bytes, never the moment each happened to be written. */
static void test_import_same_disc_id(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char first_src[NATIVE_TEST_PATH_MAX];
    char second_src[NATIVE_TEST_PATH_MAX];
    char first_iso[NK_MAX_PATH];
    static uint8_t translated[ISO_BYTES];
    size_t first_len;
    NkDiscImport result;
    NkDiscExpandStatus status;
    /* The same disc ID with different data: the first DATA.BIN sector is
       rewritten. Its block is deflated, so the compressed image's size and
       block index change with it, as a translation's do. */
    memcpy(translated, g_iso, ISO_BYTES);
    memset(translated + (size_t)DATA_FIRST * SECTOR, 'T', SECTOR);
    path_in(root, sizeof(root), "same-id-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(first_src, sizeof(first_src), "same-id-a.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(first_src, image.data, image.len);
    first_len = image.len;
    path_in(second_src, sizeof(second_src), "same-id-b.cso");
    build_ciso(&image, "CISO", 1, 0, translated, ISO_BYTES, cso_v1_kind);
    write_bytes(second_src, image.data, image.len);
    CHECK(image.len != first_len);
    stamp_write_time(first_src);
    stamp_write_time(second_src);

    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.disc_id, "TEST00042") == 0);
    snprintf(first_iso, sizeof(first_iso), "%s", result.iso_path);
    CHECK(nk_disc_import(second_src, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.disc_id, "TEST00042") == 0);
    CHECK(strcmp(result.iso_path, first_iso) != 0);
    CHECK(file_equals(first_iso, g_iso, ISO_BYTES));
    CHECK(file_equals(result.iso_path, translated, ISO_BYTES));
    /* Adding the first again reuses its own expansion. */
    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, first_iso) == 0);
    free(image.data);
    printf("PASS two images of one disc ID keep two expansions\n");
}

/* Every block stored as it is, so a change to one sector changes only that
   sector's bytes in the compressed file: its size and block index stay. */
static BlockKind stored_kind(uint32_t block) {
    (void)block;
    return BLOCK_STORED;
}

/* Two images with one size, one write time and the same first 64 KiB, which
   differ only further on (two dumps of one game, or a patch that touches a
   late file), are two imports: neither is served the other's data
   (F-f6233fe0). The same bytes under another name, in another folder and
   with another write time, are the same disc. */
static void test_import_full_content_identity(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char first_src[NATIVE_TEST_PATH_MAX];
    char second_src[NATIVE_TEST_PATH_MAX];
    char elsewhere[NATIVE_TEST_PATH_MAX];
    char copy_src[NATIVE_TEST_PATH_MAX + 32];
    char first_iso[NK_MAX_PATH];
    static uint8_t late[ISO_BYTES];
    uint8_t *first_bytes;
    size_t first_len = 0;
    NkDiscImport result;
    NkDiscExpandStatus status;
    memcpy(late, g_iso, ISO_BYTES);
    late[(size_t)50u * SECTOR + 100u] ^= 0x5Au; /* in DATA.BIN, past the first 64 KiB */
    path_in(root, sizeof(root), "identity-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(first_src, sizeof(first_src), "identity-a.cso");
    path_in(second_src, sizeof(second_src), "identity-b.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, stored_kind);
    write_bytes(first_src, image.data, image.len);
    build_ciso(&image, "CISO", 1, 0, late, ISO_BYTES, stored_kind);
    write_bytes(second_src, image.data, image.len);
    stamp_write_time(first_src);
    stamp_write_time(second_src);
    first_bytes = read_all(first_src, &first_len);
    CHECK(first_bytes != NULL && first_len == image.len && first_len > 64u * 1024u);
    CHECK(memcmp(first_bytes, image.data, 64u * 1024u) == 0);
    CHECK(memcmp(first_bytes, image.data, first_len) != 0);

    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && !result.reused);
    snprintf(first_iso, sizeof(first_iso), "%s", result.iso_path);
    if (!nk_disc_import(second_src, root, NULL, &result, &status)) {
        fprintf(stderr, "identity: %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(!result.reused);
    CHECK(strcmp(result.disc_id, "TEST00042") == 0);
    CHECK(strcmp(result.iso_path, first_iso) != 0);
    CHECK(file_equals(result.iso_path, late, ISO_BYTES));
    CHECK(file_equals(first_iso, g_iso, ISO_BYTES));

    /* The first image's bytes under another name and folder, written now. */
    path_in(elsewhere, sizeof(elsewhere), "identity-elsewhere");
    CHECK(nk_platform_mkdir_p(elsewhere));
    snprintf(copy_src, sizeof(copy_src), "%s%crenamed.cso", elsewhere,
             nk_platform_path_separator());
    write_bytes(copy_src, first_bytes, first_len);
    CHECK(nk_disc_import(copy_src, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, first_iso) == 0);
    free(first_bytes);
    free(image.data);
    printf("PASS an import is matched by its whole content, not a sample of it\n");
}

static void write_line(const char *path, const char *line) {
    FILE *f = nk_fopen_utf8(path, "wb");
    assert(f != NULL);
    assert(fprintf(f, "%s\n", line) > 0);
    assert(fclose(f) == 0);
}

static bool line_equals(const char *path, const char *expected) {
    size_t got = 0;
    uint8_t *data = read_all(path, &got);
    size_t want = strlen(expected);
    bool same = data && got == want + 1u && memcmp(data, expected, want) == 0 && data[want] == '\n';
    free(data);
    return same;
}

/* Turns this build's import of src back into the record a build before the
   full identity wrote: the image as <ID>.<fp>.cso.iso (or <ID>.cso.iso when
   unnamed), its .source holding the sampled fingerprint, <fp>.ref holding the
   disc ID, and no ref for the identity. */
static void make_sampled_record(const char *root, const char *src, const NkDiscImport *import,
                                bool unnamed, char *legacy_iso, size_t legacy_size) {
    char fingerprint[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char path[NK_MAX_PATH + 96];
    char sep = nk_platform_path_separator();
    NkDiscExpandStatus status;
    CHECK(nk_disc_legacy_fingerprint(src, NK_DISC_FORMAT_CSO, fingerprint, &status));
    CHECK(strlen(fingerprint) == NK_DISC_LEGACY_FINGERPRINT_CHARS);
    if (unnamed) {
        snprintf(legacy_iso, legacy_size, "%s%cdiscs%cTEST00042%cTEST00042.cso.iso", root, sep,
                 sep, sep);
    } else {
        snprintf(legacy_iso, legacy_size, "%s%cdiscs%cTEST00042%cTEST00042.%.16s.cso.iso", root,
                 sep, sep, sep, fingerprint);
    }
    CHECK(nk_rename_utf8(import->iso_path, legacy_iso) == 0);
    snprintf(path, sizeof(path), "%s.source", import->iso_path);
    CHECK(nk_remove_utf8(path) == 0);
    snprintf(path, sizeof(path), "%s.source", legacy_iso);
    write_line(path, fingerprint);
    snprintf(path, sizeof(path), "%s%cdiscs%cexpanded%c%s.ref", root, sep, sep, sep,
             import->identity);
    CHECK(nk_remove_utf8(path) == 0);
    snprintf(path, sizeof(path), "%s%cdiscs%cexpanded%c%s.ref", root, sep, sep, sep, fingerprint);
    write_line(path, "TEST00042");
}

/* An import an earlier build recorded under the sampled fingerprint is never
   a match on that record alone: a different file with the same sample gets
   its own expansion and leaves the record as it was, and the file the record
   is for is compared with the image byte for byte, then upgraded where it is
   (its name kept, so a library card naming it keeps working). Both earlier
   names, <ID>.<fp>.cso.iso and <ID>.cso.iso, are found. */
static void test_import_upgrades_sampled_record(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char named_root[NATIVE_TEST_PATH_MAX];
    char first_src[NATIVE_TEST_PATH_MAX];
    char second_src[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char first_sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char second_sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char expected[NK_DISC_IDENTITY_CHARS + 16];
    char sep = nk_platform_path_separator();
    static uint8_t late[ISO_BYTES];
    NkDiscImport result;
    NkDiscExpandStatus status;
    memcpy(late, g_iso, ISO_BYTES);
    late[(size_t)50u * SECTOR + 100u] ^= 0x5Au;
    path_in(root, sizeof(root), "sampled-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(first_src, sizeof(first_src), "sampled-a.cso");
    path_in(second_src, sizeof(second_src), "sampled-b.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, stored_kind);
    write_bytes(first_src, image.data, image.len);
    build_ciso(&image, "CISO", 1, 0, late, ISO_BYTES, stored_kind);
    write_bytes(second_src, image.data, image.len);
    stamp_write_time(first_src);
    stamp_write_time(second_src);
    CHECK(nk_disc_legacy_fingerprint(first_src, NK_DISC_FORMAT_CSO, first_sample, &status));
    CHECK(nk_disc_legacy_fingerprint(second_src, NK_DISC_FORMAT_CSO, second_sample, &status));
    CHECK(strcmp(first_sample, second_sample) == 0);

    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, first_src, &result, true, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);

    /* The other file with the same sample: compared, not this record's. */
    if (!nk_disc_import(second_src, root, NULL, &result, &status)) {
        fprintf(stderr, "sampled: %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(!result.reused && strcmp(result.iso_path, legacy_iso) != 0);
    CHECK(file_equals(result.iso_path, late, ISO_BYTES));
    CHECK(file_equals(legacy_iso, g_iso, ISO_BYTES));
    CHECK(line_equals(legacy_sidecar, first_sample));

    /* The record's own file: compared equal, upgraded in place. */
    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) == 0);
    CHECK(strcmp(result.disc_id, "TEST00042") == 0);
    CHECK(file_equals(legacy_iso, g_iso, ISO_BYTES));
    snprintf(expected, sizeof(expected), "sha256:%s", result.identity);
    CHECK(line_equals(legacy_sidecar, expected));
    /* From now on the identity's own ref finds it, with the sampled ref gone. */
    {
        char ref[NATIVE_TEST_PATH_MAX + 96];
        snprintf(ref, sizeof(ref), "%s%cdiscs%cexpanded%c%s.ref", root, sep, sep, sep,
                 first_sample);
        CHECK(nk_remove_utf8(ref) == 0);
    }
    CHECK(nk_disc_import(first_src, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) == 0);

    /* The named earlier form is upgraded the same way. */
    path_in(named_root, sizeof(named_root), "sampled-named-root");
    CHECK(nk_platform_mkdir_p(named_root));
    CHECK(nk_disc_import(first_src, named_root, NULL, &result, &status) && !result.reused);
    make_sampled_record(named_root, first_src, &result, false, legacy_iso, sizeof(legacy_iso));
    CHECK(nk_disc_import(first_src, named_root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) == 0);
    free(image.data);
    printf("PASS a sampled record is upgraded only for the file it holds\n");
}

/* A CSO of a 3 MiB image, every block stored, so its identity is read in
   more than one piece. Only its header is valid as a disc: these tests stop
   before the expansion. */
static void build_large_cso(Buf *image) {
    size_t len = 3u * 1024u * 1024u;
    uint8_t *iso = (uint8_t *)calloc(len, 1u);
    assert(iso != NULL);
    memcpy(iso, g_iso, ISO_BYTES);
    build_ciso(image, "CISO", 1, 0, iso, len, stored_kind);
    free(iso);
}

/* What a test does to the source once, at the first progress report past
   `after` bytes of the import's bar (identity, expansion or comparison,
   identity again). */
typedef enum {
    MEDDLE_SHRINK,  /* cut the file to `keep` bytes */
    MEDDLE_GROW,    /* append a byte */
    MEDDLE_REWRITE, /* write `bytes` (the same size) and give it the fixed write time again */
    MEDDLE_TOUCH,   /* write the same bytes again: only the write time changes */
    MEDDLE_CANCEL,  /* ask for a cancel from here on */
    MEDDLE_SWAP,    /* rename the file `other` over `path` */
    MEDDLE_RELINK   /* point the folder link `path` at the folder `other` instead */
} MeddleKind;

typedef struct {
    const char *path;
    MeddleKind kind;
    uint64_t after;
    uint64_t keep;
    const uint8_t *bytes;
    size_t len;
    const char *other;
    bool acted;
    bool refused; /* Windows: the change could not be made, the import holds the file */
    bool cancel_when_refused;
    bool cancel;
} Meddle;

/* Open the source for writing, as another program would. On Windows the
   import holds it with writes denied, so the open fails; that is recorded,
   nothing is changed, and the import is cancelled when the test asks. */
static FILE *meddle_open(Meddle *m, const char *mode) {
    FILE *f = nk_fopen_utf8(m->path, mode);
    if (!f) {
        m->refused = true;
        if (m->cancel_when_refused) m->cancel = true;
    }
    return f;
}

static bool make_folder_link(const char *link_path, const char *target);
static void remove_folder_link(const char *link_path);

static void meddle_now(Meddle *m) {
    FILE *f;
    switch (m->kind) {
    case MEDDLE_SHRINK:
#if defined(_WIN32) || defined(_WIN64)
        f = meddle_open(m, "r+b");
        if (f) {
            assert(_chsize_s(_fileno(f), (long long)m->keep) == 0);
            assert(fclose(f) == 0);
        }
#else
        assert(truncate(m->path, (off_t)m->keep) == 0);
#endif
        break;
    case MEDDLE_GROW:
        f = meddle_open(m, "ab");
        if (f) {
            assert(fputc('G', f) == 'G');
            assert(fclose(f) == 0);
        }
        break;
    case MEDDLE_REWRITE:
    case MEDDLE_TOUCH:
        f = meddle_open(m, "r+b");
        if (f) {
            assert(fwrite(m->bytes, 1, m->len, f) == m->len);
            assert(fclose(f) == 0);
            if (m->kind == MEDDLE_REWRITE) stamp_write_time(m->path);
        }
        break;
    case MEDDLE_CANCEL:
        m->cancel = true;
        break;
    case MEDDLE_SWAP:
#if defined(_WIN32) || defined(_WIN64)
        /* The import holds the file with deletes denied, so the replace fails. */
        if (!MoveFileExA(m->other, m->path, MOVEFILE_REPLACE_EXISTING)) {
            DWORD why = GetLastError();
            assert(why == ERROR_ACCESS_DENIED || why == ERROR_SHARING_VIOLATION);
            m->refused = true;
            if (m->cancel_when_refused) m->cancel = true;
        }
#else
        assert(rename(m->other, m->path) == 0);
#endif
        break;
    case MEDDLE_RELINK:
        /* The import holds the file the link led to, not the link: no host
           refuses this. */
        remove_folder_link(m->path);
        assert(make_folder_link(m->path, m->other));
        break;
    }
}

static void on_progress_meddle(uint64_t done, uint64_t total, void *user) {
    Meddle *m = (Meddle *)user;
    (void)total;
    if (!m->acted && done > m->after) {
        m->acted = true;
        meddle_now(m);
    }
}

static bool on_cancel_meddle(void *user) {
    return ((Meddle *)user)->cancel;
}

static bool host_denies_writers(void) {
#if defined(_WIN32) || defined(_WIN64)
    return true;
#else
    return false;
#endif
}

/* After a meddle: where the host denies writers (Windows), the change was
   refused (and the import then cancelled, or went on, as the test asked);
   elsewhere the import stopped as `code`. */
static void expect_meddle_refused(const char *label, const Meddle *m, bool ok,
                                  const NkDiscExpandStatus *status, const char *code) {
    if (!m->acted) {
        fprintf(stderr, "%s: the change was never made\n", label);
        CHECK(false);
    }
    if (host_denies_writers() && m->kind != MEDDLE_CANCEL) {
        if (!m->refused) {
            fprintf(stderr, "%s: a writer was let in while the import held the file\n", label);
            CHECK(false);
        }
        if (m->cancel_when_refused) code = NK_DISC_CANCELLED;
        else if (ok) return;
    }
    if (ok || strcmp(status->code, code) != 0) {
        fprintf(stderr, "%s: got ok=%d %s: %s\n", label, (int)ok, status->code, status->message);
        CHECK(false);
    }
}

/* A file that cannot be read to its end while its identity is read is a
   named import error, never a match on what was read; and a cancel then
   keeps nothing. */
static void test_import_identity_read_error_and_cancel(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char src[NATIVE_TEST_PATH_MAX];
    char discs[NATIVE_TEST_PATH_MAX + 16];
    NkDiscImport result;
    NkDiscExpandStatus status;
    Meddle meddle;
    NkDiscExpandCallbacks meddling = { on_progress_meddle, on_cancel_meddle, &meddle };
    Progress progress = { 0, 0, 0, true, 0 };
    NkDiscExpandCallbacks cancelling = { on_progress, on_cancel, &progress };
    bool ok;
    build_large_cso(&image);
    path_in(root, sizeof(root), "identity-error-root");
    CHECK(nk_platform_mkdir_p(root));
    snprintf(discs, sizeof(discs), "%s%cdiscs", root, nk_platform_path_separator());
    path_in(src, sizeof(src), "identity-error.cso");

    /* Shrinks after the identity's first piece, as a file on a drive that goes
       away does. Then the cancel below stops the import, whatever happened. */
    write_bytes(src, image.data, image.len);
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = src;
    meddle.kind = MEDDLE_SHRINK;
    meddle.keep = (uint64_t)image.len - 512u * 1024u;
    meddle.cancel_when_refused = true;
    ok = nk_disc_import(src, root, &meddling, &result, &status);
    expect_meddle_refused("shrink while hashed", &meddle, ok, &status, NK_DISC_READ_FAILED);
    CHECK(status.message[0] != '\0');
    CHECK(nk_platform_path_missing(discs));

    /* Grows while it is hashed: not the file that was measured. */
    write_bytes(src, image.data, image.len);
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = src;
    meddle.kind = MEDDLE_GROW;
    meddle.cancel_when_refused = true;
    ok = nk_disc_import(src, root, &meddling, &result, &status);
    expect_meddle_refused("grow while hashed", &meddle, ok, &status, NK_DISC_READ_FAILED);
    CHECK(nk_platform_path_missing(discs));
    CHECK(nk_platform_get_file_size(src) == (int64_t)image.len + (host_denies_writers() ? 0 : 1));

    /* Cancelled after the first piece: nothing of the import is kept. */
    write_bytes(src, image.data, image.len);
    CHECK(!nk_disc_import(src, root, &cancelling, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_CANCELLED) == 0);
    CHECK(progress.calls == 1 && progress.last_done < progress.total);
    CHECK(nk_platform_path_missing(discs));
    free(image.data);
    printf("PASS a read error or a cancel while the identity is read keeps nothing\n");
}

/* <root>/discs/expanded/<name> and <root>/discs/TEST00042/<name>. */
static void expanded_path(char *out, size_t size, const char *root, const char *name) {
    char sep = nk_platform_path_separator();
    int n = snprintf(out, size, "%s%cdiscs%cexpanded%c%s", root, sep, sep, sep, name);
    assert(n > 0 && (size_t)n < size);
}

static void title_path(char *out, size_t size, const char *root, const char *name) {
    char sep = nk_platform_path_separator();
    int n = snprintf(out, size, "%s%cdiscs%cTEST00042%c%s", root, sep, sep, sep, name);
    assert(n > 0 && (size_t)n < size);
}

/* Two stored-block CSOs of one size, one write time and the same first
   64 KiB: `first` holds g_iso, `second` the same disc with one byte changed in
   DATA.BIN. Both written; bytes of each kept for rewrites. */
typedef struct {
    char first[NATIVE_TEST_PATH_MAX];
    char second[NATIVE_TEST_PATH_MAX];
    uint8_t *first_bytes;
    uint8_t *second_bytes;
    size_t len;
} TwinImages;

static uint8_t g_late_iso[ISO_BYTES];

static void make_twins(TwinImages *t, const char *stem) {
    Buf image = { NULL, 0, 0 };
    char name[64];
    memcpy(g_late_iso, g_iso, ISO_BYTES);
    g_late_iso[(size_t)50u * SECTOR + 100u] ^= 0x5Au;
    snprintf(name, sizeof(name), "%s-a.cso", stem);
    path_in(t->first, sizeof(t->first), name);
    snprintf(name, sizeof(name), "%s-b.cso", stem);
    path_in(t->second, sizeof(t->second), name);
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, stored_kind);
    write_bytes(t->first, image.data, image.len);
    t->first_bytes = (uint8_t *)malloc(image.len);
    assert(t->first_bytes != NULL);
    memcpy(t->first_bytes, image.data, image.len);
    t->len = image.len;
    build_ciso(&image, "CISO", 1, 0, g_late_iso, ISO_BYTES, stored_kind);
    assert(image.len == t->len);
    write_bytes(t->second, image.data, image.len);
    t->second_bytes = (uint8_t *)malloc(image.len);
    assert(t->second_bytes != NULL);
    memcpy(t->second_bytes, image.data, image.len);
    stamp_write_time(t->first);
    stamp_write_time(t->second);
    free(image.data);
}

static void free_twins(TwinImages *t) {
    free(t->first_bytes);
    free(t->second_bytes);
}

/* Standard error sent to a file between begin and end, so a test can read what
   an import logged. */
typedef struct {
    int saved;
    char path[NATIVE_TEST_PATH_MAX];
} StderrCapture;

static void stderr_capture_begin(StderrCapture *c, const char *name) {
    int fd;
    path_in(c->path, sizeof(c->path), name);
    fflush(stderr);
#if defined(_WIN32) || defined(_WIN64)
    c->saved = _dup(_fileno(stderr));
    fd = _open(c->path, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
    assert(c->saved >= 0 && fd >= 0);
    assert(_dup2(fd, _fileno(stderr)) == 0);
    _close(fd);
#else
    c->saved = dup(fileno(stderr));
    fd = open(c->path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(c->saved >= 0 && fd >= 0);
    assert(dup2(fd, fileno(stderr)) >= 0);
    close(fd);
#endif
}

/* Puts standard error back; whether the captured log holds `line`. */
static bool stderr_capture_end(StderrCapture *c, const char *line) {
    char log[8192];
    size_t got;
    FILE *f;
    fflush(stderr);
#if defined(_WIN32) || defined(_WIN64)
    assert(_dup2(c->saved, _fileno(stderr)) == 0);
    _close(c->saved);
#else
    assert(dup2(c->saved, fileno(stderr)) >= 0);
    close(c->saved);
#endif
    f = nk_fopen_utf8(c->path, "rb");
    assert(f != NULL);
    got = fread(log, 1, sizeof(log) - 1, f);
    fclose(f);
    log[got] = '\0';
    return strstr(log, line) != NULL;
}

/* Every permission taken from a file and given back later, both through one
   handle or descriptor opened once, so both changes reach the file the test
   then opens by name. Windows: a security descriptor that grants no one
   anything, then none at all (everyone may again); elsewhere mode 0, then
   0600. */
typedef struct {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE handle;
#else
    int fd;
#endif
} NoAccess;

static void no_access_begin(NoAccess *n, const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    SECURITY_DESCRIPTOR descriptor;
    ACL nobody;
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                               NATIVE_TEST_PATH_MAX) > 0);
    /* Its security only: no read or write of the data, every sharing allowed, so
       the opens under test see only the permissions. */
    n->handle = CreateFileW(wide, READ_CONTROL | WRITE_DAC,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(n->handle != INVALID_HANDLE_VALUE);
    assert(InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION));
    assert(InitializeAcl(&nobody, sizeof(nobody), ACL_REVISION));
    assert(SetSecurityDescriptorDacl(&descriptor, TRUE, &nobody, FALSE));
    assert(SetKernelObjectSecurity(n->handle, DACL_SECURITY_INFORMATION, &descriptor));
#else
    n->fd = open(path, O_RDONLY | O_NOFOLLOW);
    assert(n->fd >= 0);
    assert(fchmod(n->fd, 0) == 0);
#endif
}

/* Whether this account is now refused a read of the file: false for a user no
   permission stops (root, or a Windows token using its backup privilege). */
static bool no_access_refused(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    HANDLE probe;
    bool refused;
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                               NATIVE_TEST_PATH_MAX) > 0);
    probe = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    refused = probe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED;
    if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
    return refused;
#else
    FILE *probe = nk_fopen_utf8(path, "rb");
    if (probe == NULL) return true;
    fclose(probe);
    return false;
#endif
}

static void no_access_end(NoAccess *n) {
#if defined(_WIN32) || defined(_WIN64)
    SECURITY_DESCRIPTOR descriptor;
    assert(InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION));
    assert(SetSecurityDescriptorDacl(&descriptor, TRUE, NULL, FALSE));
    assert(SetKernelObjectSecurity(n->handle, DACL_SECURITY_INFORMATION, &descriptor));
    assert(CloseHandle(n->handle));
#else
    assert(fchmod(n->fd, 0600) == 0);
    assert(close(n->fd) == 0);
#endif
}

#define SHARED_READ_LOG                                                                   \
    "[DISC_IMPORT] The disc image is open in another program, so it is read twice to " \
    "check that it does not change while it is added."

/* Nothing of an import of `identity` under root: no ref, no staging image,
   and no per-title image named for it. */
static bool nothing_recorded(const char *root, const char *identity) {
    char name[NK_DISC_IDENTITY_CHARS + 32];
    char path[NATIVE_TEST_PATH_MAX + 192];
    snprintf(name, sizeof(name), "%s.ref", identity);
    expanded_path(path, sizeof(path), root, name);
    if (!nk_platform_path_missing(path)) return false;
    snprintf(name, sizeof(name), "%s.iso", identity);
    expanded_path(path, sizeof(path), root, name);
    if (!nk_platform_path_missing(path)) return false;
    snprintf(name, sizeof(name), "TEST00042.%.16s.cso.iso", identity);
    title_path(path, sizeof(path), root, name);
    if (!nk_platform_path_missing(path)) return false;
    snprintf(name, sizeof(name), "TEST00042.%s.cso.iso", identity);
    title_path(path, sizeof(path), root, name);
    return nk_platform_path_missing(path);
}

/* The bytes recorded are the bytes expanded (review of F-f6233fe0, finding 1):
   a source rewritten in place after its identity was read, with the same size
   and write time (a copy that keeps the time, on any file system), or whose
   write time alone changes, is refused before anything is recorded, both after
   an expansion and after the comparison that upgrades a sampled record. On
   Windows the import holds the file with writes denied, so the rewrite itself
   is refused and the import records the bytes it read. */
static void test_import_source_changed(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char first_identity[NK_DISC_IDENTITY_CHARS + 1];
    uint64_t s;
    uint64_t e = ISO_BYTES;
    NkDiscImport result;
    NkDiscExpandStatus status;
    Meddle meddle;
    NkDiscExpandCallbacks meddling = { on_progress_meddle, on_cancel_meddle, &meddle };
    bool ok;
    make_twins(&t, "changed");
    s = t.len;
    CHECK(nk_disc_file_identity(t.first, NULL, first_identity, NULL, &status));

    /* Rewritten (same size, same write time) once the expansion began. */
    path_in(root, sizeof(root), "changed-expand-root");
    CHECK(nk_platform_mkdir_p(root));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = t.first;
    meddle.kind = MEDDLE_REWRITE;
    meddle.after = s;
    meddle.bytes = t.second_bytes;
    meddle.len = t.len;
    ok = nk_disc_import(t.first, root, &meddling, &result, &status);
    expect_meddle_refused("rewritten during the expansion", &meddle, ok, &status,
                          NK_DISC_READ_FAILED);
    if (host_denies_writers()) {
        CHECK(ok && file_equals(result.iso_path, g_iso, ISO_BYTES));
    } else {
        CHECK(nothing_recorded(root, first_identity));
        write_bytes(t.first, t.first_bytes, t.len);
        stamp_write_time(t.first);
    }

    /* Rewritten after the expansion ended, before anything is recorded: the
       second identity is what sees it. */
    path_in(root, sizeof(root), "changed-record-root");
    CHECK(nk_platform_mkdir_p(root));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = t.first;
    meddle.kind = MEDDLE_REWRITE;
    meddle.after = s + e - 1u;
    meddle.bytes = t.second_bytes;
    meddle.len = t.len;
    ok = nk_disc_import(t.first, root, &meddling, &result, &status);
    expect_meddle_refused("rewritten before the record", &meddle, ok, &status,
                          NK_DISC_READ_FAILED);
    if (!host_denies_writers()) {
        CHECK(nothing_recorded(root, first_identity));
        CHECK(strstr(status.message, "changed while Nakagawa was adding it") != NULL);
        /* A later add of the first file's bytes is a fresh import of them. */
        write_bytes(t.first, t.first_bytes, t.len);
        stamp_write_time(t.first);
        CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
        CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    }

    /* Only the write time changes during the expansion: the stamp sees it. */
    path_in(root, sizeof(root), "changed-touch-root");
    CHECK(nk_platform_mkdir_p(root));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = t.first;
    meddle.kind = MEDDLE_TOUCH;
    meddle.after = s;
    meddle.bytes = t.first_bytes;
    meddle.len = t.len;
    ok = nk_disc_import(t.first, root, &meddling, &result, &status);
    expect_meddle_refused("touched during the expansion", &meddle, ok, &status,
                          NK_DISC_READ_FAILED);
    if (!host_denies_writers()) {
        CHECK(nothing_recorded(root, first_identity));
        CHECK(strstr(status.message, "changed while Nakagawa was adding it") != NULL);
    }
    stamp_write_time(t.first);

    /* The same after the comparison that would upgrade a sampled record: the
       record stays sampled, no identity ref is written. */
    path_in(root, sizeof(root), "changed-upgrade-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, t.first, &result, false, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);
    CHECK(nk_disc_legacy_fingerprint(t.first, NK_DISC_FORMAT_CSO, sample, &status));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = t.first;
    meddle.kind = MEDDLE_REWRITE;
    meddle.after = s + e - 1u;
    meddle.bytes = t.second_bytes;
    meddle.len = t.len;
    ok = nk_disc_import(t.first, root, &meddling, &result, &status);
    expect_meddle_refused("rewritten after the comparison", &meddle, ok, &status,
                          NK_DISC_READ_FAILED);
    if (host_denies_writers()) {
        CHECK(ok && result.reused && strcmp(result.iso_path, legacy_iso) == 0);
    } else {
        char ref_name[NK_DISC_IDENTITY_CHARS + 8];
        char ref[NATIVE_TEST_PATH_MAX + 96];
        CHECK(line_equals(legacy_sidecar, sample));
        snprintf(ref_name, sizeof(ref_name), "%s.ref", first_identity);
        expanded_path(ref, sizeof(ref), root, ref_name);
        CHECK(nk_platform_path_missing(ref));
        CHECK(file_equals(legacy_iso, g_iso, ISO_BYTES));
    }
    free_twins(&t);
    printf("PASS a source changed during its import is never recorded\n");
}

/* Two changes made during an import, each undone before the second identity:
   RESTORE rewrites the source to other bytes once the expansion began and
   writes the first bytes back when it ends, the write time put back both
   times; RENAME moves the source away and another file of the same size and
   write time into its place once the first identity is read, and moves both
   back when the expansion ends. The second identity then reads the first
   file's bytes, so only the stamp's change time and file identity can see
   that the expansion read something else (review round 2 of F-f6233fe0). */
typedef enum { UNDONE_RESTORE, UNDONE_RENAME } UndoneKind;

typedef struct {
    UndoneKind kind;
    const char *path;
    const char *other;    /* RENAME: the file moved into place */
    const char *away;     /* RENAME: where the source waits */
    const uint8_t *first; /* RESTORE: the source's bytes */
    const uint8_t *second;
    size_t len;
    uint64_t change_after;
    uint64_t undo_after;
    int stage;
    bool refused;
#if defined(_WIN32) || defined(_WIN64)
    HANDLE writer; /* RESTORE: another program's handle with write access */
#endif
} Undone;

static void undone_write(Undone *u, const uint8_t *bytes) {
#if defined(_WIN32) || defined(_WIN64)
    FILETIME stamp;
    DWORD wrote = 0;
    LARGE_INTEGER at;
    stamp.dwLowDateTime = 0x69050000u;
    stamp.dwHighDateTime = 0x01D5C036u;
    at.QuadPart = 0;
    assert(SetFilePointerEx(u->writer, at, NULL, FILE_BEGIN));
    assert(WriteFile(u->writer, bytes, (DWORD)u->len, &wrote, NULL) && wrote == u->len);
    assert(FlushFileBuffers(u->writer));
    assert(SetFileTime(u->writer, NULL, NULL, &stamp));
#else
    write_bytes(u->path, bytes, u->len);
    stamp_write_time(u->path);
#endif
}

static void on_progress_undone(uint64_t done, uint64_t total, void *user) {
    Undone *u = (Undone *)user;
    (void)total;
    if (u->stage == 0 && done > u->change_after) {
        u->stage = 1;
        if (u->kind == UNDONE_RESTORE) {
            undone_write(u, u->second);
        } else if (nk_rename_utf8(u->path, u->away) != 0) {
            u->refused = true; /* Windows: the import holds the file */
        } else {
            CHECK(nk_rename_utf8(u->other, u->path) == 0);
        }
    } else if (u->stage == 1 && done > u->undo_after) {
        u->stage = 2;
        if (u->kind == UNDONE_RESTORE) {
            undone_write(u, u->first);
        } else if (!u->refused) {
            CHECK(nk_rename_utf8(u->path, u->other) == 0);
            CHECK(nk_rename_utf8(u->away, u->path) == 0);
        }
    }
}

static void test_import_change_undone(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char other[NATIVE_TEST_PATH_MAX];
    char away[NATIVE_TEST_PATH_MAX];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    NkDiscImport result;
    NkDiscExpandStatus status;
    Undone undone;
    NkDiscExpandCallbacks hooks = { on_progress_undone, NULL, &undone };
    bool ok;
    make_twins(&t, "undone");
    CHECK(nk_disc_file_identity(t.first, NULL, identity, NULL, &status));

    /* Rewritten and written back, the write time put back each time. Windows
       denies writers while the import holds the file, so the test plays a
       program that already had it open for writing: the import reads it
       shared, and that program's writes are what is checked. */
    path_in(root, sizeof(root), "undone-restore-root");
    CHECK(nk_platform_mkdir_p(root));
    memset(&undone, 0, sizeof(undone));
    undone.kind = UNDONE_RESTORE;
    undone.path = t.first;
    undone.first = t.first_bytes;
    undone.second = t.second_bytes;
    undone.len = t.len;
    undone.change_after = t.len;
    undone.undo_after = t.len + ISO_BYTES - 1u;
#if defined(_WIN32) || defined(_WIN64)
    {
        WCHAR wide[NATIVE_TEST_PATH_MAX];
        assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t.first, -1, wide,
                                   NATIVE_TEST_PATH_MAX) > 0);
        undone.writer = CreateFileW(wide, GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        assert(undone.writer != INVALID_HANDLE_VALUE);
    }
#endif
    ok = nk_disc_import(t.first, root, &hooks, &result, &status);
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(undone.writer);
#endif
    if (undone.stage != 2 || ok || strcmp(status.code, NK_DISC_READ_FAILED) != 0) {
        fprintf(stderr, "rewritten and written back: stage=%d ok=%d %s: %s\n", undone.stage,
                (int)ok, status.code, status.message);
        CHECK(false);
    }
    CHECK(strstr(status.message, "changed while Nakagawa was adding it") != NULL);
    CHECK(nothing_recorded(root, identity));
    CHECK(file_equals(t.first, t.first_bytes, t.len));

    /* Moved away and back by rename, another file in its place meanwhile. */
    path_in(root, sizeof(root), "undone-rename-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(other, sizeof(other), "undone-other.cso");
    path_in(away, sizeof(away), "undone-away.cso");
    write_bytes(other, t.second_bytes, t.len);
    stamp_write_time(other);
    memset(&undone, 0, sizeof(undone));
    undone.kind = UNDONE_RENAME;
    undone.path = t.first;
    undone.other = other;
    undone.away = away;
    undone.change_after = t.len - 1u;
    undone.undo_after = t.len + ISO_BYTES - 1u;
    ok = nk_disc_import(t.first, root, &hooks, &result, &status);
    /* Refused at once (the stamp right after the first identity): put the
       files back as the second step would have. */
    if (undone.stage == 1 && !undone.refused) {
        CHECK(nk_rename_utf8(t.first, other) == 0);
        CHECK(nk_rename_utf8(away, t.first) == 0);
    }
    CHECK(undone.stage >= 1);
    if (host_denies_writers()) {
        /* Held: the source cannot be moved away while it is added. */
        CHECK(undone.refused && ok && file_equals(result.iso_path, g_iso, ISO_BYTES));
    } else if (ok || strcmp(status.code, NK_DISC_READ_FAILED) != 0) {
        fprintf(stderr, "moved away and back: ok=%d %s: %s\n", (int)ok, status.code,
                status.message);
        CHECK(false);
    } else {
        CHECK(nothing_recorded(root, identity));
        CHECK(file_equals(t.first, t.first_bytes, t.len));
    }
    free_twins(&t);
    printf("PASS a change undone before the second identity is still seen\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* A file another program has open for writing (a seeding or syncing program)
   is added, read shared and checked twice: unchanged, it is imported; written
   during the import, it is refused and nothing is recorded. */
static void test_import_open_for_writing_elsewhere(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    NkDiscImport result;
    NkDiscExpandStatus status;
    Undone undone;
    NkDiscExpandCallbacks hooks = { on_progress_undone, NULL, &undone };
    bool ok;
    make_twins(&t, "in-use");
    CHECK(nk_disc_file_identity(t.first, NULL, identity, NULL, &status));
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t.first, -1, wide,
                               NATIVE_TEST_PATH_MAX) > 0);
    memset(&undone, 0, sizeof(undone));
    undone.writer = CreateFileW(wide, GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(undone.writer != INVALID_HANDLE_VALUE);

    /* Open for writing elsewhere, not written: imported, and the log says it
       was read shared. */
    path_in(root, sizeof(root), "in-use-root");
    CHECK(nk_platform_mkdir_p(root));
    {
        StderrCapture capture;
        bool logged;
        stderr_capture_begin(&capture, "in-use-stderr.log");
        ok = nk_disc_import(t.first, root, NULL, &result, &status);
        logged = stderr_capture_end(&capture, SHARED_READ_LOG);
        if (!logged) fprintf(stderr, "in use: the shared read was not logged\n");
        CHECK(logged);
    }
    if (!ok) fprintf(stderr, "in use: %s: %s\n", status.code, status.message);
    CHECK(ok && !result.reused && file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(strcmp(result.identity, identity) == 0);

    /* Written through that program's handle during the expansion: refused. */
    path_in(root, sizeof(root), "in-use-written-root");
    CHECK(nk_platform_mkdir_p(root));
    undone.kind = UNDONE_RESTORE;
    undone.path = t.first;
    undone.first = t.second_bytes; /* left as written */
    undone.second = t.second_bytes;
    undone.len = t.len;
    undone.change_after = t.len;
    undone.undo_after = UINT64_MAX;
    ok = nk_disc_import(t.first, root, &hooks, &result, &status);
    CloseHandle(undone.writer);
    CHECK(undone.stage == 1);
    if (ok || strcmp(status.code, NK_DISC_READ_FAILED) != 0) {
        fprintf(stderr, "in use, written: ok=%d %s: %s\n", (int)ok, status.code, status.message);
        CHECK(false);
    }
    CHECK(nothing_recorded(root, identity));
    free_twins(&t);
    printf("PASS a file open for writing elsewhere is read shared and checked twice\n");
}
#endif

/* Cancel while a sampled record is compared: nothing is written, the record
   stays as it was. */
static void test_import_cancel_during_comparison(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    NkDiscImport result;
    NkDiscExpandStatus status;
    Meddle meddle;
    NkDiscExpandCallbacks meddling = { on_progress_meddle, on_cancel_meddle, &meddle };
    make_twins(&t, "compare-cancel");
    path_in(root, sizeof(root), "compare-cancel-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, t.first, &result, true, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);
    CHECK(nk_disc_legacy_fingerprint(t.first, NK_DISC_FORMAT_CSO, sample, &status));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = t.first;
    meddle.kind = MEDDLE_CANCEL;
    meddle.after = t.len;
    CHECK(!nk_disc_import(t.first, root, &meddling, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_CANCELLED) == 0);
    CHECK(strstr(status.message, "before anything was written") != NULL);
    CHECK(line_equals(legacy_sidecar, sample));
    CHECK(file_equals(legacy_iso, g_iso, ISO_BYTES));
    CHECK(nothing_recorded(root, result.identity));
    free_twins(&t);
    printf("PASS a cancel during the comparison writes nothing\n");
}

/* A sampled record whose image is short, or cannot be read, is not shown to
   be the file's expansion: the file gets its own expansion and the record is
   left as it was (review of F-f6233fe0, finding 5). */
static void test_import_stored_image_short_or_unreadable(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    NkDiscImport result;
    NkDiscExpandStatus status;
    make_twins(&t, "stored-bad");
    CHECK(nk_disc_legacy_fingerprint(t.first, NK_DISC_FORMAT_CSO, sample, &status));

    /* Short: a stored image cut by 2 KiB. */
    path_in(root, sizeof(root), "stored-short-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, t.first, &result, true, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);
    write_bytes(legacy_iso, g_iso, ISO_BYTES - SECTOR);
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) != 0);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(line_equals(legacy_sidecar, sample));

    /* Unreadable: Windows, held open by another program with no sharing;
       elsewhere, no read permission (skipped where the test runs as a user no
       permission stops). */
    path_in(root, sizeof(root), "stored-unreadable-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, t.first, &result, true, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);
    {
        bool unreadable;
#if defined(_WIN32) || defined(_WIN64)
        WCHAR wide[NATIVE_TEST_PATH_MAX];
        HANDLE held;
        assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, legacy_iso, -1, wide,
                                   NATIVE_TEST_PATH_MAX) > 0);
        held = CreateFileW(wide, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           NULL);
        assert(held != INVALID_HANDLE_VALUE);
        unreadable = true;
#else
        NoAccess no_access;
        no_access_begin(&no_access, legacy_iso);
        unreadable = no_access_refused(legacy_iso);
#endif
        if (unreadable) {
            bool ok = nk_disc_import(t.first, root, NULL, &result, &status);
            if (!ok) fprintf(stderr, "unreadable stored image: %s: %s\n", status.code,
                             status.message);
            CHECK(ok && !result.reused && strcmp(result.iso_path, legacy_iso) != 0);
            CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
            CHECK(line_equals(legacy_sidecar, sample));
        } else {
            printf("SKIP unreadable stored image: this user reads a file with no permission\n");
        }
#if defined(_WIN32) || defined(_WIN64)
        CloseHandle(held);
#else
        no_access_end(&no_access);
#endif
    }
    free_twins(&t);
    printf("PASS a short or unreadable stored image gets a fresh expansion\n");
}

/* A source this account may not read: the refusal says access was denied, not
   that the drive may be gone (NoAccess: no permission at all; skipped where the
   test runs as a user no permission stops). An ordinary
   import, held with writes denied, logs no shared read. */
static void test_import_access_denied(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    NkDiscImport result;
    NkDiscExpandStatus status;
    NoAccess no_access;
    bool denied;
    bool ok;
    make_twins(&t, "denied");
    path_in(root, sizeof(root), "denied-root");
    CHECK(nk_platform_mkdir_p(root));
    {
        StderrCapture capture;
        bool logged;
        stderr_capture_begin(&capture, "held-stderr.log");
        ok = nk_disc_import(t.second, root, NULL, &result, &status);
        logged = stderr_capture_end(&capture, SHARED_READ_LOG);
        if (logged) fprintf(stderr, "held: a shared read was logged for a file nobody writes\n");
        CHECK(ok && !logged);
    }
    no_access_begin(&no_access, t.first);
    denied = no_access_refused(t.first);
    if (denied) {
        ok = nk_disc_import(t.first, root, NULL, &result, &status);
        if (ok || strcmp(status.code, NK_DISC_READ_FAILED) != 0 ||
            strstr(status.message, "Access to the disc image was denied") == NULL) {
            fprintf(stderr, "access denied: ok=%d %s: %s\n", (int)ok, status.code,
                    status.message);
            CHECK(false);
        }
    } else {
        printf("SKIP access denied: this user reads a file it has no permission for\n");
    }
    no_access_end(&no_access);
    free_twins(&t);
    printf("PASS a source this account may not read is refused as access denied\n");
}

/* The clock this system stamps a file's change with, in the stamp's own units. */
static uint64_t file_clock_now(void) {
#if defined(_WIN32) || defined(_WIN64)
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
#else
    struct timespec now;
#if defined(CLOCK_REALTIME_COARSE)
    assert(clock_gettime(CLOCK_REALTIME_COARSE, &now) == 0);
#else
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
#endif
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
#endif
}

/* #5967: change times move with the clock's tick. A stamp taken in the tick of the file's last
   change was the same after another change in that tick, so a file rewritten and put back while
   it was added passed as unchanged. The stamp of a file changed just now is past its tick. */
static void test_source_stamp_is_past_its_tick(void) {
    TwinImages t;
    NkDiscSourceStamp stamp;
    NkDiscExpandStatus status;
    int early = 0;
    int missed = 0;
    make_twins(&t, "stamp-tick");
    for (int i = 0; i < 20; i++) {
        write_bytes(t.first, t.first_bytes, t.len);
        stamp_write_time(t.first);
        CHECK(nk_disc_source_stamp(t.first, &stamp));
        if (stamp.changed == 0) {
            free_twins(&t);
            printf("SKIP stamp past its tick: this file system reports no change time\n");
            return;
        }
        if (file_clock_now() <= stamp.changed) early++;
        write_bytes(t.first, t.second_bytes, t.len);
        write_bytes(t.first, t.first_bytes, t.len);
        stamp_write_time(t.first);
        if (nk_disc_source_unchanged(t.first, &stamp, &status)) missed++;
    }
    if (early != 0 || missed != 0) {
        fprintf(stderr, "stamp: %d of 20 taken within the tick of the last change, %d changes "
                        "missed\n", early, missed);
        CHECK(false);
    }
    free_twins(&t);

    /* The tick of the change itself is not past it. */
    for (int i = 0; i < 5; i++) {
        const uint64_t now = file_clock_now();
        CHECK(nk_platform_file_clock_past(now) && file_clock_now() > now);
    }
    /* A time from another clock, far ahead, is not waited for; none at all is past. */
    CHECK(nk_platform_file_clock_past(0u));
    CHECK(!nk_platform_file_clock_past(file_clock_now() * 2u));
    printf("PASS a stamp is past the clock tick of the file's last change\n");
}

/* A stamp field read the first time and 0 the next (or the other way round)
   is a change; a field 0 both times is one the file system does not keep. */
static void test_source_stamp_field_lost(void) {
    TwinImages t;
    NkDiscSourceStamp stamp;
    NkDiscSourceStamp lost;
    NkDiscExpandStatus status;
    int fields = 0;
    make_twins(&t, "stamp-lost");
    CHECK(nk_disc_source_stamp(t.first, &stamp));
    CHECK(nk_disc_source_unchanged(t.first, &stamp, &status));
    if (stamp.changed != 0) {
        lost = stamp;
        lost.changed = 0;
        CHECK(!nk_disc_source_unchanged(t.first, &lost, &status));
        CHECK(strcmp(status.code, NK_DISC_READ_FAILED) == 0);
        fields++;
    }
    if (stamp.volume != 0) {
        lost = stamp;
        lost.volume = 0;
        CHECK(!nk_disc_source_unchanged(t.first, &lost, &status));
        fields++;
    }
    if (stamp.file_id != 0) {
        lost = stamp;
        lost.file_id = 0;
        if (nk_disc_source_unchanged(t.first, &lost, &status)) {
            fprintf(stderr, "stamp: a file identity read once and lost the next time "
                            "was taken as unchanged\n");
            CHECK(false);
        }
        fields++;
    }
    free_twins(&t);
    if (fields == 0) {
        printf("SKIP stamp field lost: this file system reports no change time or file identity\n");
    } else {
        printf("PASS a stamp field read once and not again is a change (%d fields)\n", fields);
    }
}

/* Records that are not whole are never a match: an upgrade interrupted
   between its ref and its .source, a malformed .source or ref, and a ref that
   names an image recorded for another identity. */
static void test_import_damaged_records(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char legacy_iso[NK_MAX_PATH + 64];
    char legacy_sidecar[NK_MAX_PATH + 80];
    char sample[NK_DISC_LEGACY_FINGERPRINT_CHARS + 1];
    char name[NK_DISC_IDENTITY_CHARS + 64];
    char ref[NATIVE_TEST_PATH_MAX + 192];
    char sidecar[NK_MAX_PATH + 16];
    char first_iso[NK_MAX_PATH];
    char second_iso[NK_MAX_PATH];
    char first_identity[NK_DISC_IDENTITY_CHARS + 1];
    char expected[NK_DISC_IDENTITY_CHARS + 16];
    const char *base;
    NkDiscImport result;
    NkDiscExpandStatus status;
    make_twins(&t, "damaged");
    CHECK(nk_disc_legacy_fingerprint(t.first, NK_DISC_FORMAT_CSO, sample, &status));
    CHECK(nk_disc_file_identity(t.first, NULL, first_identity, NULL, &status));

    /* Interrupted upgrade: the identity's ref written, the .source still the
       sampled one. The other file with the same sample is not matched; the
       record's own file is compared and the upgrade finished. */
    path_in(root, sizeof(root), "damaged-upgrade-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    make_sampled_record(root, t.first, &result, false, legacy_iso, sizeof(legacy_iso));
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.source", legacy_iso);
    base = strrchr(legacy_iso, nk_platform_path_separator()) + 1;
    snprintf(name, sizeof(name), "%s.ref", first_identity);
    expanded_path(ref, sizeof(ref), root, name);
    snprintf(expected, sizeof(expected), "TEST00042 %s", base);
    write_line(ref, expected);
    CHECK(nk_disc_import(t.second, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) != 0);
    CHECK(file_equals(result.iso_path, g_late_iso, ISO_BYTES));
    CHECK(line_equals(legacy_sidecar, sample));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, legacy_iso) == 0);
    snprintf(expected, sizeof(expected), "sha256:%s", first_identity);
    CHECK(line_equals(legacy_sidecar, expected));

    /* A malformed sha256: .source: not this file's record. The image under
       that name is left alone, as one whose owner is not known; the file gets
       the name of its whole identity. */
    path_in(root, sizeof(root), "damaged-source-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    snprintf(first_iso, sizeof(first_iso), "%s", result.iso_path);
    snprintf(sidecar, sizeof(sidecar), "%s.source", first_iso);
    write_line(sidecar, "sha256:0123");
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    snprintf(name, sizeof(name), "TEST00042.%s.cso.iso", first_identity);
    CHECK(strstr(result.iso_path, name) != NULL);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(line_equals(sidecar, "sha256:0123"));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && result.reused);
    CHECK(strstr(result.iso_path, name) != NULL);

    /* A malformed ref: not a match; the file's own image under its own name
       is replaced by a fresh expansion of the same bytes. */
    path_in(root, sizeof(root), "damaged-ref-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    snprintf(first_iso, sizeof(first_iso), "%s", result.iso_path);
    snprintf(name, sizeof(name), "%s.ref", first_identity);
    expanded_path(ref, sizeof(ref), root, name);
    write_line(ref, "TEST00042 ../../elsewhere.iso");
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.iso_path, first_iso) == 0);
    CHECK(file_equals(first_iso, g_iso, ISO_BYTES));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && result.reused);

    /* A ref naming the other file's image (recorded for its identity): not a
       match, and that image is left as it is. */
    path_in(root, sizeof(root), "damaged-other-root");
    CHECK(nk_platform_mkdir_p(root));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    snprintf(first_iso, sizeof(first_iso), "%s", result.iso_path);
    CHECK(nk_disc_import(t.second, root, NULL, &result, &status) && !result.reused);
    snprintf(second_iso, sizeof(second_iso), "%s", result.iso_path);
    base = strrchr(second_iso, nk_platform_path_separator()) + 1;
    snprintf(name, sizeof(name), "%s.ref", first_identity);
    expanded_path(ref, sizeof(ref), root, name);
    snprintf(expected, sizeof(expected), "TEST00042 %s", base);
    write_line(ref, expected);
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);
    CHECK(strcmp(result.iso_path, first_iso) == 0);
    CHECK(file_equals(first_iso, g_iso, ISO_BYTES));
    CHECK(file_equals(second_iso, g_late_iso, ISO_BYTES));
    free_twins(&t);
    printf("PASS damaged records are never a match\n");
}

/* An image under the short per-title name that is recorded for another
   identity (the first 16 hex digits of two identities alike, which takes a
   crafted file) is never overwritten: the newcomer takes the name of its whole
   identity (review of F-f6233fe0, finding 3). While that name is being placed
   its lock is held, so another import that would take it is refused as busy;
   and a record that cannot be written after the move removes the image again
   and says so (finding 4). */
static void test_import_name_collision(void) {
    TwinImages t;
    char root[NATIVE_TEST_PATH_MAX];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    char other[NK_DISC_IDENTITY_CHARS + 1];
    char name[NK_DISC_IDENTITY_CHARS + 64];
    char short_iso[NATIVE_TEST_PATH_MAX + 192];
    char short_sidecar[NATIVE_TEST_PATH_MAX + 200];
    char full_iso[NATIVE_TEST_PATH_MAX + 192];
    char path[NATIVE_TEST_PATH_MAX + 192];
    char line[NK_DISC_IDENTITY_CHARS + 16];
    NkDiscImport result;
    NkDiscExpandStatus status;
    NkFileLock held;
    make_twins(&t, "collide");
    CHECK(nk_disc_file_identity(t.first, NULL, identity, NULL, &status));
    /* Another identity with the same first 16 hex digits. */
    snprintf(other, sizeof(other), "%.16s%s", identity,
             "000000000000000000000000000000000000000000000000");
    CHECK(strcmp(other, identity) != 0 && strlen(other) == NK_DISC_IDENTITY_CHARS);

    /* An earlier import of that other identity sits under the short name. */
    path_in(root, sizeof(root), "collide-root");
    CHECK(nk_platform_mkdir_p(root));
    snprintf(name, sizeof(name), "TEST00042.%.16s.cso.iso", identity);
    title_path(short_iso, sizeof(short_iso), root, name);
    title_path(path, sizeof(path), root, "");
    CHECK(nk_platform_mkdir_p(path));
    write_bytes(short_iso, g_late_iso, ISO_BYTES);
    snprintf(short_sidecar, sizeof(short_sidecar), "%s.source", short_iso);
    snprintf(line, sizeof(line), "sha256:%s", other);
    write_line(short_sidecar, line);
    snprintf(name, sizeof(name), "TEST00042.%s.cso.iso", identity);
    title_path(full_iso, sizeof(full_iso), root, name);

    if (!nk_disc_import(t.first, root, NULL, &result, &status)) {
        fprintf(stderr, "collision: %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(!result.reused && strcmp(result.iso_path, full_iso) == 0);
    CHECK(file_equals(full_iso, g_iso, ISO_BYTES));
    CHECK(file_equals(short_iso, g_late_iso, ISO_BYTES));
    CHECK(line_equals(short_sidecar, line));
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && result.reused);
    CHECK(strcmp(result.iso_path, full_iso) == 0);

    /* The short name's lock held by another import: refused as busy, nothing
       of this one kept. */
    path_in(root, sizeof(root), "collide-busy-root");
    CHECK(nk_platform_mkdir_p(root));
    expanded_path(path, sizeof(path), root, "");
    CHECK(nk_platform_mkdir_p(path));
    snprintf(name, sizeof(name), "TEST00042.%.16s.cso.lock", identity);
    expanded_path(path, sizeof(path), root, name);
    CHECK(nk_platform_file_lock_acquire(&held, path, 0u));
    CHECK(!nk_disc_import(t.first, root, NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_IMPORT_BUSY) == 0);
    CHECK(nothing_recorded(root, identity));
    nk_platform_file_lock_release(&held);
    CHECK(nk_disc_import(t.first, root, NULL, &result, &status) && !result.reused);

    /* The record cannot be written after the move (its ref's name is taken by
       a folder): the image just moved is removed again and the message says
       what failed. */
    path_in(root, sizeof(root), "collide-record-root");
    CHECK(nk_platform_mkdir_p(root));
    snprintf(name, sizeof(name), "%s.ref", identity);
    expanded_path(path, sizeof(path), root, name);
    CHECK(nk_platform_mkdir_p(path));
    CHECK(!nk_disc_import(t.first, root, NULL, &result, &status));
    CHECK(strcmp(status.code, NK_DISC_WRITE_FAILED) == 0);
    CHECK(strstr(status.message, "record could not be written") != NULL);
    snprintf(name, sizeof(name), "TEST00042.%.16s.cso.iso", identity);
    title_path(path, sizeof(path), root, name);
    CHECK(nk_platform_path_missing(path));
    snprintf(name, sizeof(name), "%s.iso", identity);
    expanded_path(path, sizeof(path), root, name);
    CHECK(nk_platform_path_missing(path));
    free_twins(&t);
    printf("PASS an image recorded for another identity is never overwritten\n");
}

typedef struct {
    const char *source;
    const char *root;
    uint64_t source_bytes;
    int nested_calls;
    bool nested_ok;
    char nested_code[48];
} NestedImport;

/* Starts a second import of the same file while the first is part-way
   through writing its partial image, as a second program would: past the
   source's identity (the first source_bytes of the progress). */
static void on_progress_import_again(uint64_t done, uint64_t total, void *user) {
    NestedImport *n = (NestedImport *)user;
    if (done > n->source_bytes && done < total && n->nested_calls == 0) {
        NkDiscImport again;
        NkDiscExpandStatus status;
        n->nested_calls++;
        n->nested_ok = nk_disc_import(n->source, n->root, NULL, &again, &status);
        snprintf(n->nested_code, sizeof(n->nested_code), "%s", status.code);
    }
}

static void test_import_busy(void) {
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char src[NATIVE_TEST_PATH_MAX];
    NkDiscImport result;
    NkDiscExpandStatus status;
    NestedImport nested;
    NkDiscExpandCallbacks callbacks = { on_progress_import_again, NULL, &nested };
    path_in(root, sizeof(root), "busy-root");
    CHECK(nk_platform_mkdir_p(root));
    path_in(src, sizeof(src), "busy.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);
    memset(&nested, 0, sizeof(nested));
    nested.source = src;
    nested.root = root;
    nested.source_bytes = image.len;
    if (!nk_disc_import(src, root, &callbacks, &result, &status)) {
        fprintf(stderr, "busy: %s: %s\n", status.code, status.message);
        CHECK(false);
    }
    CHECK(nested.nested_calls == 1);
    if (nested.nested_ok || strcmp(nested.nested_code, NK_DISC_IMPORT_BUSY) != 0) {
        fprintf(stderr, "busy: the second import gave ok=%d code=%s\n", (int)nested.nested_ok,
                nested.nested_code);
        CHECK(false);
    }
    CHECK(!result.reused && file_equals(result.iso_path, g_iso, ISO_BYTES));
    /* Once the first is done, the lock is free and the file is reused. */
    CHECK(nk_disc_import(src, root, NULL, &result, &status) && result.reused);
    free(image.data);
    printf("PASS a second import of the same file meanwhile is refused as busy\n");
}

/* A flush that fails fails the import (#5627), and nothing of it is kept: the image's own,
   its folder's before either record is written, each record's, and the folder's again for
   the .source's name. */
static void test_import_flush_failure(void) {
#if defined(NK_TEST_WRAP_SYNC)
    static const struct {
        const char *name;
        long file_at, dir_at;
        const char *says;
        bool ref_written; /* when the flush fails */
    } legs[] = {
        { "image", 0, -1, "expanded disc image could not be written", false },
        { "image-folder", -1, 0, "record could not be written", false },
        { "ref", 1, -1, "record could not be written", false },
        { "source", 2, -1, "record could not be written", true },
        { "source-folder", -1, 1, "record could not be written", true },
    };
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char src[NATIVE_TEST_PATH_MAX];
    char ref[NATIVE_TEST_PATH_MAX + 192];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    char name[NK_DISC_IDENTITY_CHARS + 16];
    NkDiscImport result;
    NkDiscExpandStatus status;
    path_in(src, sizeof(src), "flush.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);
    CHECK(nk_disc_file_identity(src, NULL, identity, NULL, &status));
    for (size_t i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
        bool ok;
        snprintf(name, sizeof(name), "flush-%s", legs[i].name);
        path_in(root, sizeof(root), name);
        CHECK(nk_platform_mkdir_p(root));
        snprintf(name, sizeof(name), "%s.ref", identity);
        expanded_path(ref, sizeof(ref), root, name);
        s_sync_watch = ref;
        s_sync_watch_present = false;
        s_sync_file_fail_at = legs[i].file_at;
        s_sync_dir_fail_at = legs[i].dir_at;
        ok = nk_disc_import(src, root, NULL, &result, &status);
        s_sync_file_fail_at = -1;
        s_sync_dir_fail_at = -1;
        s_sync_watch = NULL;
        if (ok || strcmp(status.code, NK_DISC_WRITE_FAILED) != 0 ||
            strstr(status.message, legs[i].says) == NULL ||
            s_sync_watch_present != legs[i].ref_written) {
            fprintf(stderr, "flush %s: ok=%d ref=%d %s: %s\n", legs[i].name, (int)ok,
                    (int)s_sync_watch_present, status.code, status.message);
            CHECK(false);
        }
        CHECK(nothing_recorded(root, identity));
        snprintf(name, sizeof(name), "%s.iso.part", identity);
        expanded_path(ref, sizeof(ref), root, name);
        CHECK(nk_platform_path_missing(ref));
        /* The same file imports once the drive takes it. Both folder flushes are for the
           folder the image went to, before the records and after them. */
        s_sync_dir_count = 0;
        CHECK(nk_disc_import(src, root, NULL, &result, &status) && !result.reused);
        CHECK(s_sync_dir_count == 2);
        for (size_t d = 0; d < 2; d++) {
            size_t len = strlen(s_sync_dirs[d]);
            CHECK(len > 0 && strncmp(result.iso_path, s_sync_dirs[d], len) == 0 &&
                  strrchr(result.iso_path, nk_platform_path_separator()) == result.iso_path + len);
        }
        CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    }
    free(image.data);
    printf("PASS a flush that fails fails the import and keeps nothing\n");
#else
    printf("SKIP a flush that fails: this linker has no --wrap\n");
#endif
}

/* What a stopped import left in discs/expanded goes with the next import of any file
   (#5627), a reuse included; a staging image whose lock another import holds, and every
   other file, stays. */
static void test_import_removes_leftovers(void) {
    static const char hex[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde";
    Buf image = { NULL, 0, 0 };
    char root[NATIVE_TEST_PATH_MAX];
    char src[NATIVE_TEST_PATH_MAX];
    char name[NK_DISC_IDENTITY_CHARS + 16];
    char stopped_part[NATIVE_TEST_PATH_MAX + 192];
    char stopped_lock[NATIVE_TEST_PATH_MAX + 192];
    char stopped_whole[NATIVE_TEST_PATH_MAX + 192];
    char busy_part[NATIVE_TEST_PATH_MAX + 192];
    char busy_lock[NATIVE_TEST_PATH_MAX + 192];
    char own_part[NATIVE_TEST_PATH_MAX + 192];
    char kept_ref[NATIVE_TEST_PATH_MAX + 192];
    char kept_other[NATIVE_TEST_PATH_MAX + 192];
    NkDiscImport result;
    NkDiscExpandStatus status;
    NkFileLock held;
    path_in(root, sizeof(root), "leftover-root");
    expanded_path(own_part, sizeof(own_part), root, "");
    CHECK(nk_platform_mkdir_p(own_part));
    /* 63 digits and one more: identities no file here has. */
    snprintf(name, sizeof(name), "%s1.iso.part", hex);
    expanded_path(stopped_part, sizeof(stopped_part), root, name);
    snprintf(name, sizeof(name), "%s1.lock", hex);
    expanded_path(stopped_lock, sizeof(stopped_lock), root, name);
    snprintf(name, sizeof(name), "%s1.ref", hex);
    expanded_path(kept_ref, sizeof(kept_ref), root, name);
    snprintf(name, sizeof(name), "%s2.iso", hex);
    expanded_path(stopped_whole, sizeof(stopped_whole), root, name);
    snprintf(name, sizeof(name), "%s3.iso.part", hex);
    expanded_path(busy_part, sizeof(busy_part), root, name);
    snprintf(name, sizeof(name), "%s3.lock", hex);
    expanded_path(busy_lock, sizeof(busy_lock), root, name);
    expanded_path(kept_other, sizeof(kept_other), root, "mine.iso.part");
    write_bytes(stopped_part, g_iso, SECTOR);
    write_bytes(stopped_lock, g_iso, 0);
    write_bytes(stopped_whole, g_iso, ISO_BYTES);
    write_bytes(busy_part, g_iso, SECTOR);
    write_bytes(kept_ref, g_iso, 1);
    write_bytes(kept_other, g_iso, 1);
    CHECK(nk_platform_file_lock_acquire(&held, busy_lock, 0u));

    path_in(src, sizeof(src), "leftover.cso");
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, cso_v1_kind);
    write_bytes(src, image.data, image.len);
    CHECK(nk_disc_import(src, root, NULL, &result, &status) && !result.reused);
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(nk_platform_path_missing(stopped_part));
    CHECK(nk_platform_path_missing(stopped_whole));
    CHECK(nk_platform_path_missing(stopped_lock));
    CHECK(!nk_platform_path_missing(busy_part));
    CHECK(!nk_platform_path_missing(kept_ref) && !nk_platform_path_missing(kept_other));

    /* The lock let go: the next import, a reuse, takes that one and its own. */
    nk_platform_file_lock_release(&held);
    snprintf(name, sizeof(name), "%s.iso.part", result.identity);
    expanded_path(own_part, sizeof(own_part), root, name);
    write_bytes(own_part, g_iso, SECTOR);
    CHECK(nk_disc_import(src, root, NULL, &result, &status) && result.reused);
    CHECK(nk_platform_path_missing(busy_part) && nk_platform_path_missing(own_part));
    CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));
    CHECK(!nk_platform_path_missing(kept_ref) && !nk_platform_path_missing(kept_other));
    free(image.data);
    printf("PASS what a stopped import left is removed by the next import\n");
}

/* A failed import deletes its lock file while it still holds the lock (#3183 review): the
   delete works on a file that is open and locked (FILE_SHARE_DELETE on Windows, unlink on
   POSIX), and the name then locks again as a new file, at once where the name is gone at
   once (POSIX, and Windows' POSIX-semantics delete), or once the holder lets go where the
   delete stays pending until the last handle closes (Windows' older semantics). */
static void test_lock_file_deleted_while_held(void) {
    char path[NATIVE_TEST_PATH_MAX];
    NkFileLock first;
    NkFileLock second;
    bool gone_at_once;
    path_in(path, sizeof(path), "held-then-deleted.lock");
    CHECK(nk_platform_file_lock_acquire(&first, path, 0u));
    CHECK(!nk_platform_file_lock_acquire(&second, path, 0u));
    CHECK(nk_remove_utf8(path) == 0);
    gone_at_once = nk_platform_path_missing(path);
    if (gone_at_once) {
        CHECK(nk_platform_file_lock_acquire(&second, path, 0u));
        CHECK(!nk_platform_path_missing(path));
        nk_platform_file_lock_release(&first);
    } else {
        CHECK(!nk_platform_file_lock_acquire(&second, path, 0u));
        nk_platform_file_lock_release(&first);
        CHECK(nk_platform_path_missing(path));
        CHECK(nk_platform_file_lock_acquire(&second, path, 0u));
    }
    nk_platform_file_lock_release(&second);
    CHECK(nk_remove_utf8(path) == 0);
    printf("PASS a lock file deleted while held locks again as a new file (%s)\n",
           gone_at_once ? "the name went at once" : "the name went at the release");
}

#if !defined(_WIN32) && !defined(_WIN64)
/* #3299: a waiter blocked on a lock file that its holder unlinks, or replaces with another
   file of the same name, must not take the lock on the old file when the holder releases it.
   nk_platform_file_lock_acquire's re-check drops that lock and opens the name again, so the
   waiter ends up holding the file the name opens and a later caller is refused. The waiter is
   a child process (flock locks belong to the open file, not the process), so no thread
   library is needed. It waits up to 10 s; the holder waits 300 ms before it changes the name,
   long enough for the waiter to have opened the old file. A slower waiter opens the new file
   at once and the test still passes, only without exercising the re-check. */
static bool sleep_ms(long ms) {
    struct timespec pause = {ms / 1000L, (ms % 1000L) * 1000000L};
    while (nanosleep(&pause, &pause) != 0) {
        if (errno != EINTR) return false;
    }
    return true;
}

static void lock_waiter_sees_replaced_name(bool keep_old_file) {
    char path[NATIVE_TEST_PATH_MAX];
    char kept[NATIVE_TEST_PATH_MAX];
    char fresh[NATIVE_TEST_PATH_MAX];
    int report[2];
    int finish[2];
    char got = 0;
    char done = 'q';
    int child_status = 0;
    NkFileLock holder;
    NkFileLock later;
    pid_t child;
    path_in(path, sizeof(path), keep_old_file ? "replaced-under-waiter.lock"
                                              : "unlinked-under-waiter.lock");
    path_in(kept, sizeof(kept), "replaced-under-waiter.kept");
    path_in(fresh, sizeof(fresh), "replaced-under-waiter.new");
    CHECK(nk_platform_file_lock_acquire(&holder, path, 0u));
    CHECK(pipe(report) == 0);
    CHECK(pipe(finish) == 0);
    fflush(NULL);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        NkFileLock waiter;
        char answer;
        close(report[0]);
        close(finish[1]);
        answer = nk_platform_file_lock_acquire(&waiter, path, 10000u) ? 'y' : 'n';
        if (write(report[1], &answer, 1) != 1) _exit(2);
        /* Held until the parent has tried the name itself. */
        if (read(finish[0], &answer, 1) != 1) _exit(3);
        nk_platform_file_lock_release(&waiter);
        _exit(0);
    }
    close(report[1]);
    close(finish[0]);
    CHECK(sleep_ms(300));
    if (keep_old_file) {
        /* The old file keeps a link, so only the identity comparison sees the change. */
        CHECK(link(path, kept) == 0);
        write_bytes(fresh, (const uint8_t *)"", 0);
        CHECK(rename(fresh, path) == 0);
    } else {
        CHECK(nk_remove_utf8(path) == 0);
    }
    nk_platform_file_lock_release(&holder);
    CHECK(read(report[0], &got, 1) == 1);
    CHECK(got == 'y');
    /* The waiter holds the file the name opens now, so the name stays locked. */
    CHECK(!nk_platform_file_lock_acquire(&later, path, 0u));
    CHECK(write(finish[1], &done, 1) == 1);
    CHECK(waitpid(child, &child_status, 0) == child);
    CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    close(report[0]);
    close(finish[1]);
    CHECK(nk_platform_file_lock_acquire(&later, path, 0u));
    nk_platform_file_lock_release(&later);
    CHECK(nk_remove_utf8(path) == 0);
    if (keep_old_file) CHECK(nk_remove_utf8(kept) == 0);
}

static void test_lock_waiter_after_name_changes(void) {
    lock_waiter_sees_replaced_name(false);
    lock_waiter_sees_replaced_name(true);
    printf("PASS a waiter never locks a file its name no longer opens (deleted, replaced)\n");
}

/* #3299: four threads contend on one lock path while each holder unlinks the file before
   releasing it (as a failed disc import does). Without nk_platform_file_lock_acquire's
   inode/link re-check, a waiter that opened the old inode before the unlink acquires flock
   on the unlinked inode while another thread locks a newly created inode of the same name,
   producing concurrent holders (double_holders > 0). */
typedef struct {
    const char *path;
    struct timespec deadline;
    pthread_mutex_t mu;
    int active;
    unsigned long long total_locks;
    unsigned long long double_holders;
    unsigned long long acquire_failures;
} LockStressState;

static bool monotonic_before(const struct timespec *deadline) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec < deadline->tv_sec ||
           (now.tv_sec == deadline->tv_sec && now.tv_nsec < deadline->tv_nsec);
}

static void *lock_stress_worker(void *arg) {
    LockStressState *st = (LockStressState *)arg;
    while (monotonic_before(&st->deadline)) {
        NkFileLock lock;
        bool stop = false;
        if (!nk_platform_file_lock_acquire(&lock, st->path, 5000u)) {
            pthread_mutex_lock(&st->mu);
            st->acquire_failures++;
            pthread_mutex_unlock(&st->mu);
            break;
        }
        pthread_mutex_lock(&st->mu);
        st->active++;
        if (st->active > 1) st->double_holders++;
        st->total_locks++;
        stop = st->double_holders > 0u;
        pthread_mutex_unlock(&st->mu);

        /* Yield while holding the lock so any thread holding a stale inode overlaps here. */
        sched_yield();

        /* Leave the critical section before unlinking the lock name (just as a failed
           disc import finishes cleanup before removing its lock file): once the name is
           gone, another thread may legitimately create and lock the new inode. */
        pthread_mutex_lock(&st->mu);
        st->active--;
        pthread_mutex_unlock(&st->mu);

        (void)nk_remove_utf8(st->path);
        nk_platform_file_lock_release(&lock);
        if (stop) break;
    }
    return NULL;
}

static void test_lock_acquire_threaded_stress(void) {
    char path[NATIVE_TEST_PATH_MAX];
    LockStressState st;
    pthread_t threads[4];
    int i;
    path_in(path, sizeof(path), "stress-recheck.lock");
    memset(&st, 0, sizeof(st));
    st.path = path;
    CHECK(pthread_mutex_init(&st.mu, NULL) == 0);
    clock_gettime(CLOCK_MONOTONIC, &st.deadline);
    st.deadline.tv_sec += 2;

    for (i = 0; i < 4; i++) {
        CHECK(pthread_create(&threads[i], NULL, lock_stress_worker, &st) == 0);
    }
    for (i = 0; i < 4; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    pthread_mutex_destroy(&st.mu);
    (void)nk_remove_utf8(path);

    CHECK(st.total_locks > 0u);
    CHECK(st.acquire_failures == 0u);
    CHECK(st.double_holders == 0u);
    printf("PASS threaded lock stress: 0 double holders in %llu locks\n",
           st.total_locks);
}

/* #3299: when the re-check drops a lock taken on an unlinked file after timeout_ms has
   already elapsed, nk_platform_file_lock_acquire must return false instead of reopening
   the name and ignoring the timeout. That exit is NK_FILE_LOCK_HELD: another holder had
   the lock for the whole wait, which the launcher shows as a stick in use, never as a
   saves folder it cannot lock (#2744). */
typedef struct {
    const char *path;
    unsigned timeout_ms;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started;
    bool acquired;
    NkFileLockFailure failure;
} ReopenTimeoutState;

static void *reopen_timeout_waiter(void *arg) {
    ReopenTimeoutState *st = (ReopenTimeoutState *)arg;
    NkFileLock waiter;
    pthread_mutex_lock(&st->mu);
    st->started = true;
    pthread_cond_signal(&st->cv);
    pthread_mutex_unlock(&st->mu);

    st->acquired = nk_platform_file_lock_acquire(&waiter, st->path, st->timeout_ms);
    st->failure = waiter.failure;
    if (st->acquired) nk_platform_file_lock_release(&waiter);
    return NULL;
}

static void test_lock_acquire_reopen_respects_timeout(void) {
    char path[NATIVE_TEST_PATH_MAX];
    NkFileLock holder;
    ReopenTimeoutState st;
    pthread_t thread;
    path_in(path, sizeof(path), "reopen-timeout.lock");
    CHECK(nk_platform_file_lock_acquire(&holder, path, 0u));

    memset(&st, 0, sizeof(st));
    st.path = path;
    /* Shorter than nk_platform_posix.c's 50 ms EWOULDBLOCK backoff: the waiter's first
       wakeup lands past timeout_ms, where flock succeeds on the unlinked fd and hits
       the reopen path. */
    st.timeout_ms = 40u;
    CHECK(pthread_mutex_init(&st.mu, NULL) == 0);
    CHECK(pthread_cond_init(&st.cv, NULL) == 0);
    CHECK(pthread_create(&thread, NULL, reopen_timeout_waiter, &st) == 0);

    pthread_mutex_lock(&st.mu);
    while (!st.started) pthread_cond_wait(&st.cv, &st.mu);
    pthread_mutex_unlock(&st.mu);

    /* Unlink and release while the waiter is inside its 50 ms backoff on the old fd. */
    CHECK(sleep_ms(25));
    CHECK(nk_remove_utf8(path) == 0);
    nk_platform_file_lock_release(&holder);

    CHECK(pthread_join(thread, NULL) == 0);
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    (void)nk_remove_utf8(path);

    CHECK(!st.acquired);
    CHECK(st.failure == NK_FILE_LOCK_HELD);
    printf("PASS lock acquire reopen path honours timeout\n");
}
#else
/* The Win32 re-check: a waiter whose lock lands on a file its holder deleted meanwhile drops
   it, and past timeout_ms returns false with NK_FILE_LOCK_HELD, the lock in use for the whole
   wait, never IO (#2744: the launcher shows IO as a saves folder it cannot lock). Both
   handles share delete, so the deleted name stays, delete pending, until the waiter closes. */
typedef struct {
    const char *path;
    HANDLE started;
    bool acquired;
    NkFileLockFailure failure;
} RecheckTimeoutState;

static DWORD WINAPI recheck_timeout_waiter(LPVOID arg) {
    RecheckTimeoutState *st = (RecheckTimeoutState *)arg;
    NkFileLock waiter;
    SetEvent(st->started);
    /* Shorter than nk_platform_win32.c's 50 ms backoff: the waiter's second LockFileEx lands
       past timeout_ms, on the deleted file. */
    st->acquired = nk_platform_file_lock_acquire(&waiter, st->path, 40u);
    st->failure = waiter.failure;
    if (st->acquired) nk_platform_file_lock_release(&waiter);
    return 0;
}

static void test_lock_acquire_recheck_exit_is_held(void) {
    char path[NATIVE_TEST_PATH_MAX];
    NkFileLock holder;
    RecheckTimeoutState st;
    HANDLE thread;
    path_in(path, sizeof(path), "recheck-timeout.lock");
    CHECK(nk_platform_file_lock_acquire(&holder, path, 0u));
    memset(&st, 0, sizeof(st));
    st.path = path;
    st.started = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(st.started != NULL);
    thread = CreateThread(NULL, 0, recheck_timeout_waiter, &st, 0, NULL);
    CHECK(thread != NULL);
    CHECK(WaitForSingleObject(st.started, INFINITE) == WAIT_OBJECT_0);

    /* Delete and release while the waiter is inside its 50 ms backoff on the old handle. */
    Sleep(25);
    CHECK(nk_remove_utf8(path) == 0);
    nk_platform_file_lock_release(&holder);

    CHECK(WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(thread);
    CloseHandle(st.started);
    (void)nk_remove_utf8(path);

    CHECK(!st.acquired);
    CHECK(st.failure == NK_FILE_LOCK_HELD);
    printf("PASS lock acquire re-check exit past the timeout is HELD\n");
}
#endif

/* Review S2 of PR #2855: the folder a moved expansion leaves is removed by one
   call that refuses a folder holding anything, so a file another import places
   there at that moment is never removed with it. */
static void test_remove_empty_dir(void) {
    char dir[NATIVE_TEST_PATH_MAX];
    char file[NATIVE_TEST_PATH_MAX];
    static const unsigned char other[] = "another import";
    path_in(dir, sizeof(dir), "old-folder");
    CHECK(nk_platform_mkdir_p(dir));
    CHECK(snprintf(file, sizeof(file), "%s%cother.iso", dir, nk_platform_path_separator()) > 0);
    write_bytes(file, other, sizeof(other));
    CHECK(!nk_platform_remove_empty_dir(dir));
    CHECK(file_equals(file, other, sizeof(other)));
    CHECK(nk_remove_utf8(file) == 0);
    CHECK(nk_platform_remove_empty_dir(dir));
    CHECK(nk_platform_path_missing(dir));
    CHECK(!nk_platform_remove_empty_dir(dir));
    printf("PASS a folder is removed only while it is empty\n");
}

/* A folder link at link_path leading to target: a symlink on POSIX, a junction (which needs
   no rights) on Windows. False where the host cannot make one. */
static bool make_folder_link(const char *link_path, const char *target) {
#if defined(_WIN32) || defined(_WIN64)
    char command[NATIVE_TEST_PATH_MAX * 3];
    int written = snprintf(command, sizeof(command), "cmd /c mklink /J \"%s\" \"%s\" >NUL",
                           link_path, target);
    return written > 0 && (size_t)written < sizeof(command) && system(command) == 0;
#else
    return symlink(target, link_path) == 0;
#endif
}

static void remove_folder_link(const char *link_path) {
#if defined(_WIN32) || defined(_WIN64)
    assert(RemoveDirectoryA(link_path) != 0);
#else
    assert(unlink(link_path) == 0);
#endif
}

static int g_link_legs_not_run;

/* Review S1 of PR #2855: a link to a folder is not the folder. remove_empty_dir refuses it
   on both hosts (POSIX rmdir fails with ENOTDIR, the Windows backend refuses a reparse
   point), for a link to an empty folder as well as one to a folder that holds something,
   and leaves the link and its target as they were. */
static void test_remove_empty_dir_refuses_a_link(void) {
    char target[NATIVE_TEST_PATH_MAX];
    char link[NATIVE_TEST_PATH_MAX];
    char file[NATIVE_TEST_PATH_MAX];
    static const unsigned char other[] = "kept";
    path_in(target, sizeof(target), "link-target");
    path_in(link, sizeof(link), "link-to-folder");
    CHECK(nk_platform_mkdir_p(target));
    if (!make_folder_link(link, target)) {
        printf("NOT_RUN: remove_empty_dir with a link: this host cannot make a folder link\n");
        g_link_legs_not_run++;
        CHECK(nk_platform_remove_empty_dir(target));
        return;
    }
    CHECK(!nk_platform_remove_empty_dir(link));
    CHECK(!nk_platform_path_missing(link));
    CHECK(!nk_platform_path_missing(target));
    CHECK(snprintf(file, sizeof(file), "%s%cheld.bin", target, nk_platform_path_separator()) > 0);
    write_bytes(file, other, sizeof(other));
    CHECK(!nk_platform_remove_empty_dir(link));
    CHECK(file_equals(file, other, sizeof(other)));
    CHECK(nk_remove_utf8(file) == 0);
    /* The target, once emptied, is still an ordinary empty folder; the link goes first. */
#if defined(_WIN32) || defined(_WIN64)
    CHECK(RemoveDirectoryA(link) != 0);
#else
    CHECK(unlink(link) == 0);
#endif
    CHECK(nk_platform_remove_empty_dir(target));
    printf("PASS a link to a folder is not removed as an empty folder\n");
}

/* #3909: a link on the input path is followed, as the file system opens it, and
   the stamp is taken through it, so the file it leads to must stay the file
   that is read. A stable folder link to an image adds that image. A link
   pointed elsewhere while the image is read, at a copy with the same bytes and
   write time, is refused by name and keeps nothing: only the stamp's volume,
   file ID and change time tell the copy apart. A copy renamed over the path is
   refused the same way where the rename can happen; on Windows the import's
   hold refuses the rename itself. */
static void test_import_through_a_link_or_a_swap(void) {
    char dir_a[NATIVE_TEST_PATH_MAX];
    char dir_b[NATIVE_TEST_PATH_MAX];
    char image_a[NATIVE_TEST_PATH_MAX + 16];
    char image_b[NATIVE_TEST_PATH_MAX + 16];
    char link[NATIVE_TEST_PATH_MAX];
    char source[NATIVE_TEST_PATH_MAX + 16];
    char swapped[NATIVE_TEST_PATH_MAX];
    char spare[NATIVE_TEST_PATH_MAX];
    char root[NATIVE_TEST_PATH_MAX];
    char identity[NK_DISC_IDENTITY_CHARS + 1];
    char sep = nk_platform_path_separator();
    Buf image = { NULL, 0, 0 };
    NkDiscImport result;
    NkDiscExpandStatus status;
    Meddle meddle;
    NkDiscExpandCallbacks meddling = { on_progress_meddle, on_cancel_meddle, &meddle };
    bool ok;
    int leg;
    build_ciso(&image, "CISO", 1, 0, g_iso, ISO_BYTES, stored_kind);
    path_in(dir_a, sizeof(dir_a), "linked-a");
    path_in(dir_b, sizeof(dir_b), "linked-b");
    CHECK(nk_platform_mkdir_p(dir_a) && nk_platform_mkdir_p(dir_b));
    CHECK(snprintf(image_a, sizeof(image_a), "%s%cgame.cso", dir_a, sep) > 0);
    CHECK(snprintf(image_b, sizeof(image_b), "%s%cgame.cso", dir_b, sep) > 0);
    write_bytes(image_a, image.data, image.len);
    write_bytes(image_b, image.data, image.len);
    stamp_write_time(image_a);
    stamp_write_time(image_b);
    CHECK(nk_disc_file_identity(image_a, NULL, identity, NULL, &status));

    path_in(link, sizeof(link), "linked");
    if (!make_folder_link(link, dir_a)) {
        printf("NOT_RUN: an import through a folder link: this host cannot make a folder link\n");
        g_link_legs_not_run++;
    } else {
        CHECK(snprintf(source, sizeof(source), "%s%cgame.cso", link, sep) > 0);
        /* A stable link: followed, and the image it leads to is added. */
        path_in(root, sizeof(root), "linked-stable-root");
        CHECK(nk_platform_mkdir_p(root));
        CHECK(nk_disc_import(source, root, NULL, &result, &status));
        CHECK(strcmp(result.identity, identity) == 0 && !result.reused);
        CHECK(file_equals(result.iso_path, g_iso, ISO_BYTES));

        /* Pointed at the copy while the identity is read (leg 0) and while the
           image is expanded (leg 1). */
        for (leg = 0; leg < 2; leg++) {
            path_in(root, sizeof(root), leg ? "linked-expand-root" : "linked-identity-root");
            CHECK(nk_platform_mkdir_p(root));
            memset(&meddle, 0, sizeof(meddle));
            meddle.path = link;
            meddle.kind = MEDDLE_RELINK;
            meddle.other = dir_b;
            meddle.after = leg ? (uint64_t)image.len : 0u;
            ok = nk_disc_import(source, root, &meddling, &result, &status);
            if (!meddle.acted || ok || strcmp(status.code, NK_DISC_READ_FAILED) != 0 ||
                strstr(status.message, "changed while Nakagawa was adding it") == NULL) {
                fprintf(stderr, "link pointed elsewhere (leg %d): acted=%d ok=%d %s: %s\n", leg,
                        (int)meddle.acted, (int)ok, status.code, status.message);
                CHECK(false);
            }
            CHECK(nothing_recorded(root, identity));
            remove_folder_link(link);
            CHECK(make_folder_link(link, dir_a));
        }
        remove_folder_link(link);
        printf("PASS a folder link on the input path is followed; one pointed elsewhere during "
               "the read is refused\n");
    }

    /* A copy renamed over the path while the image is expanded. */
    path_in(swapped, sizeof(swapped), "swapped.cso");
    path_in(spare, sizeof(spare), "swapped-spare.cso");
    write_bytes(swapped, image.data, image.len);
    write_bytes(spare, image.data, image.len);
    stamp_write_time(swapped);
    stamp_write_time(spare);
    path_in(root, sizeof(root), "swapped-root");
    CHECK(nk_platform_mkdir_p(root));
    memset(&meddle, 0, sizeof(meddle));
    meddle.path = swapped;
    meddle.kind = MEDDLE_SWAP;
    meddle.other = spare;
    meddle.after = (uint64_t)image.len;
    meddle.cancel_when_refused = true;
    ok = nk_disc_import(swapped, root, &meddling, &result, &status);
    expect_meddle_refused("renamed over during the expansion", &meddle, ok, &status,
                          NK_DISC_READ_FAILED);
    CHECK(nothing_recorded(root, identity));
    if (host_denies_writers()) {
        CHECK(!nk_platform_path_missing(spare));
    } else {
        CHECK(strstr(status.message, "changed while Nakagawa was adding it") != NULL);
        CHECK(nk_platform_path_missing(spare));
    }
    free(image.data);
    printf("PASS a file renamed over the input during the read is refused\n");
}

int main(void) {
    char name[64];
    native_test_create_root("disc-expand");
    native_test_isolate_user_data_roots();
    snprintf(name, sizeof(name), "fixtures");
    {
        int n = snprintf(g_dir, sizeof(g_dir), "%s%c%s", native_test_get_root(),
                         nk_platform_path_separator(), name);
        assert(n > 0 && (size_t)n < sizeof(g_dir));
    }
    assert(nk_platform_mkdir_p(g_dir));
    build_iso(g_iso, true);
    build_iso(g_other_iso, false);
    nk_disc_chd_register();

    test_cso_zso_round_trips();
    test_chd_round_trips();
    test_malformed_refused();
    test_chd_huffman_gap_is_deterministic();
    test_chd_flac_empty_hunk_refused();
    test_chd_flac_fully_wasted_side_channel();
    test_chd_huff_allocation_failures();
    test_cancel_removes_partial();
#if defined(_WIN32) || defined(_WIN64)
    test_held_image_takes_its_place();
#endif
    test_import_and_reuse();
    test_import_expecting_a_disc();
    test_import_expecting_a_disc_over_a_sampled_record();
    test_chd_damaged_metadata();
    test_chd_raw_sha1();
    test_chd_header_caps();
    test_chd_unknown_codec();
    test_refusals_name_a_step();
    test_import_same_disc_id();
    test_import_full_content_identity();
    test_import_upgrades_sampled_record();
    test_import_identity_read_error_and_cancel();
    test_import_source_changed();
    test_import_change_undone();
#if defined(_WIN32) || defined(_WIN64)
    test_import_open_for_writing_elsewhere();
#endif
    test_import_cancel_during_comparison();
    test_import_stored_image_short_or_unreadable();
    test_import_access_denied();
    test_source_stamp_is_past_its_tick();
    test_source_stamp_field_lost();
    test_import_damaged_records();
    test_import_name_collision();
    test_import_busy();
    test_import_flush_failure();
    test_import_removes_leftovers();
    test_lock_file_deleted_while_held();
#if !defined(_WIN32) && !defined(_WIN64)
    test_lock_waiter_after_name_changes();
    test_lock_acquire_threaded_stress();
    test_lock_acquire_reopen_respects_timeout();
#else
    test_lock_acquire_recheck_exit_is_held();
    printf("SKIP threaded lock stress and name-change waiter (#3299): POSIX flock tests\n");
#endif
    test_remove_empty_dir();
    test_remove_empty_dir_refuses_a_link();
    test_import_through_a_link_or_a_swap();
    if (g_link_legs_not_run > 0) {
        printf("SKIP test_disc_expand (exit 77): %d link leg(s) NOT_RUN because this host cannot "
               "make a folder link; every other check passed\n", g_link_legs_not_run);
        return 77;
    }
    printf("test_disc_expand: %d checks passed\n", g_checks);
    return 0;
}
