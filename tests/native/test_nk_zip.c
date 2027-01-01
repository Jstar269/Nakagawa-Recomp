/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The store-only ZIP reader and writer behind save backups (#1883,
 * src/core/nk_zip.c): a round trip keeps every name and byte, and every
 * hostile or damaged archive is refused with its own status before a byte is
 * written. The hostile archives are built here byte by byte, since the writer
 * refuses to make them. */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1     /* symlink(), which -std=c99 leaves out */
#endif

#include "nk_platform.h"
#include "nk_zip.h"
#include "native_test_isolation.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32) && !defined(_WIN64)
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, what)                                                        \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (what));     \
        }                                                                        \
    } while (0)

/* ---- A raw archive builder: any name, any field ---- */

typedef struct {
    const char *name;
    size_t name_size;          /* 0: strlen(name) */
    const char *data;
    uint32_t size;
    const uint8_t *central_extra;
    uint16_t central_extra_size;
    const uint8_t *local_extra;
    uint16_t local_extra_size;
} TItem;

/* With NK_TEST_WRAP_FREAD the link wraps fread (-Wl,--wrap=fread: the
   native-core-tests recipe, and CMake where the linker has --wrap), so the
   nested-header test can count what the reader reads from the file instead of
   timing it: a clock reading moves with machine load, a count of reads does
   not. Without the wrap the count is skipped by name. */
#if defined(NK_TEST_WRAP_FREAD)
size_t __real_fread(void *buf, size_t size, size_t count, FILE *file);
size_t __wrap_fread(void *buf, size_t size, size_t count, FILE *file);
static bool s_fread_counting = false;
static unsigned long s_fread_calls = 0;
static uint64_t s_fread_bytes = 0;
size_t __wrap_fread(void *buf, size_t size, size_t count, FILE *file) {
    const size_t got = __real_fread(buf, size, count, file);
    if (s_fread_counting) {
        s_fread_calls++;
        s_fread_bytes += (uint64_t)got * size;
    }
    return got;
}
#if defined(__ANDROID__)
/* bionic's checked headers turn a fread into a buffer of known size into this call. */
size_t __real___fread_chk(void *buf, size_t size, size_t count, FILE *file, size_t room);
size_t __wrap___fread_chk(void *buf, size_t size, size_t count, FILE *file, size_t room);
size_t __wrap___fread_chk(void *buf, size_t size, size_t count, FILE *file, size_t room) {
    const size_t got = __real___fread_chk(buf, size, count, file, room);
    if (s_fread_counting) {
        s_fread_calls++;
        s_fread_bytes += (uint64_t)got * size;
    }
    return got;
}
#endif
#endif

#define TZIP_CAP 16384u
#define TZIP_ITEMS 8u

typedef struct {
    uint8_t buf[TZIP_CAP];
    size_t size;
    size_t local[TZIP_ITEMS];
    size_t data[TZIP_ITEMS];
    size_t central[TZIP_ITEMS];
    size_t central_offset;
    size_t end;
} TZip;

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void tzip_bytes(TZip *z, const void *data, size_t size) {
    if (z->size + size > TZIP_CAP) {
        fprintf(stderr, "test archive too large\n");
        exit(1);
    }
    if (size) memcpy(z->buf + z->size, data, size);
    z->size += size;
}

/* A valid store-only archive of `items`, with an optional comment and, when
   asked, a ZIP64 end locator between the central directory and the end. */
static void tzip_build_ex(TZip *z, const TItem *items, size_t n, const char *comment,
                          bool zip64_locator) {
    uint8_t h[46];
    memset(z, 0, sizeof(*z));
    for (size_t i = 0; i < n; ++i) {
        size_t name_size = items[i].name_size ? items[i].name_size : strlen(items[i].name);
        uint32_t crc = nk_zip_crc32(0u, items[i].data, items[i].size);
        z->local[i] = z->size;
        memset(h, 0, sizeof(h));
        put32(h, 0x04034b50u);
        put16(h + 4, 10u);
        put32(h + 14, crc);
        put32(h + 18, items[i].size);
        put32(h + 22, items[i].size);
        put16(h + 26, (uint16_t)name_size);
        put16(h + 28, items[i].local_extra_size);
        tzip_bytes(z, h, 30);
        tzip_bytes(z, items[i].name, name_size);
        tzip_bytes(z, items[i].local_extra, items[i].local_extra_size);
        z->data[i] = z->size;
        tzip_bytes(z, items[i].data, items[i].size);
    }
    z->central_offset = z->size;
    for (size_t i = 0; i < n; ++i) {
        size_t name_size = items[i].name_size ? items[i].name_size : strlen(items[i].name);
        uint32_t crc = nk_zip_crc32(0u, items[i].data, items[i].size);
        z->central[i] = z->size;
        memset(h, 0, sizeof(h));
        put32(h, 0x02014b50u);
        put16(h + 4, 20u);
        put16(h + 6, 10u);
        put32(h + 16, crc);
        put32(h + 20, items[i].size);
        put32(h + 24, items[i].size);
        put16(h + 28, (uint16_t)name_size);
        put16(h + 30, items[i].central_extra_size);
        put32(h + 42, (uint32_t)z->local[i]);
        tzip_bytes(z, h, 46);
        tzip_bytes(z, items[i].name, name_size);
        tzip_bytes(z, items[i].central_extra, items[i].central_extra_size);
    }
    {
        size_t central_size = z->size - z->central_offset;
        size_t comment_size = comment ? strlen(comment) : 0u;
        if (zip64_locator) {
            uint8_t locator[20];
            memset(locator, 0, sizeof(locator));
            put32(locator, 0x07064b50u);
            tzip_bytes(z, locator, sizeof(locator));
        }
        z->end = z->size;
        memset(h, 0, sizeof(h));
        put32(h, 0x06054b50u);
        put16(h + 8, (uint16_t)n);
        put16(h + 10, (uint16_t)n);
        put32(h + 12, (uint32_t)central_size);
        put32(h + 16, (uint32_t)z->central_offset);
        put16(h + 20, (uint16_t)comment_size);
        tzip_bytes(z, h, 22);
        tzip_bytes(z, comment, comment_size);
    }
}

static void tzip_build(TZip *z, const TItem *items, size_t n) {
    tzip_build_ex(z, items, n, NULL, false);
}

static NkZipStatus tzip_open(const TZip *z, NkZipError *err) {
    NkZipReader *reader = NULL;
    NkZipStatus status = nk_zip_reader_open_memory(&reader, z->buf, z->size, err);
    if (status == NK_ZIP_OK) {
        status = nk_zip_reader_verify(reader, err);
        nk_zip_reader_close(reader);
    } else if (reader != NULL) {
        nk_zip_reader_close(reader);
        status = NK_ZIP_STATUS_COUNT; /* a failed open must not hand out a reader */
    }
    return status;
}

static void expect_status(const TZip *z, NkZipStatus want, const char *what) {
    NkZipError err;
    NkZipStatus got = tzip_open(z, &err);
    char line[256];
    snprintf(line, sizeof(line), "%s: want %s, got %s (%s)", what, nk_zip_status_code(want),
             nk_zip_status_code(got), err.entry);
    CHECK(got == want && err.status == want, line);
}

static const TItem k_save = {"PSP/SAVEDATA/TEST00001DATA/DATA.BIN", 0, "save bytes", 10, NULL, 0,
                             NULL, 0};

static void expect_name(const char *name, size_t size, NkZipStatus want, const char *what) {
    TItem item = k_save;
    TZip z;
    item.name = name;
    item.name_size = size;
    tzip_build(&z, &item, 1);
    expect_status(&z, want, what);
    CHECK(nk_zip_check_name(name, size ? size : strlen(name), NULL) == want, what);
}

/* ---- Host files ---- */

static void path_join(char *out, size_t cap, const char *a, const char *b) {
    int n = snprintf(out, cap, "%s%c%s", a, nk_platform_path_separator(), b);
    if (n <= 0 || (size_t)n >= cap) {
        fprintf(stderr, "path too long\n");
        exit(1);
    }
    for (char *p = out + strlen(a) + 1; *p; ++p) {
        if (*p == '/') *p = nk_platform_path_separator();
    }
}

static void write_file(const char *path, const void *data, size_t size) {
    char parent[1024];
    char *cut;
    FILE *f;
    snprintf(parent, sizeof(parent), "%s", path);
    cut = strrchr(parent, nk_platform_path_separator());
    if (cut) {
        *cut = '\0';
        (void)nk_platform_mkdir_p(parent);
    }
    f = nk_fopen_utf8(path, "wb");
    if (!f || (size && fwrite(data, 1, size, f) != size) || fclose(f) != 0) {
        fprintf(stderr, "could not write %s\n", path);
        exit(1);
    }
}

static size_t read_file(const char *path, uint8_t *out, size_t cap) {
    FILE *f = nk_fopen_utf8(path, "rb");
    size_t n;
    if (!f) return (size_t)-1;
    n = fread(out, 1, cap, f);
    fclose(f);
    return n;
}

static bool file_equals(const char *path, const void *data, size_t size) {
    static uint8_t buf[1u << 20];
    size_t n = read_file(path, buf, sizeof(buf));
    return n == size && (size == 0 || memcmp(buf, data, size) == 0);
}

static bool folder_is_empty_cb(const char *name, bool is_dir, void *ctx) {
    (void)name;
    (void)is_dir;
    *(bool *)ctx = false;
    return false;
}

static bool folder_is_empty(const char *path) {
    bool empty = true;
    return nk_platform_list_dir(path, folder_is_empty_cb, &empty) && empty;
}

static bool stop_at_confirmation(void *ctx, uint64_t bytes) {
    unsigned *calls = (unsigned *)ctx;
    (void)bytes;
    return ++*calls < 2u;
}

static void test_empty_entry_can_stop_confirmation(const char *root) {
    char folder[1024], zip[1024], empty[1024];
    NkZipError err;
    unsigned calls = 0u;
    const NkZipWatch watch = {stop_at_confirmation, &calls};
    path_join(folder, sizeof(folder), root, "confirm-empty");
    path_join(empty, sizeof(empty), folder, "empty");
    path_join(zip, sizeof(zip), root, "confirm-empty.zip");
    CHECK(nk_platform_mkdir_p(empty), "make an empty confirmation entry");
    CHECK(nk_zip_write_watched(folder, NULL, 0u, zip, 0x5964u, 0x7a00u, NULL,
                               NULL, NULL, &watch, &err) == NK_ZIP_ERR_STOPPED && calls == 2u,
          "cancel is seen before confirming an empty folder");
    CHECK(!nk_platform_file_exists(zip), "stopped confirmation leaves no archive");
}

/* ---- Tests ---- */

static void test_round_trip(const char *root) {
    static uint8_t big[200000];
    char tree[1024], zip[1024], out[1024], path[1024];
    NkZipReader *reader = NULL;
    NkZipError err;
    size_t entries = 0;
    uint64_t bytes = 0;
    const char *names[] = {"PSP/SAVEDATA/TEST00001DATA/PARAM.SFO",
                           "PSP/SAVEDATA/TEST00001DATA/DATA.BIN",
                           "PSP/SAVEDATA/TEST00001DATA/EMPTY.BIN",
                           "PSP/GAME/readme \xE3\x82\xBB\xE3\x83\xBC\xE3\x83\x96.txt"};
    for (size_t i = 0; i < sizeof(big); ++i) big[i] = (uint8_t)(i * 131u + 7u);
    path_join(tree, sizeof(tree), root, "tree");
    path_join(zip, sizeof(zip), root, "tree.zip");
    path_join(out, sizeof(out), root, "out");
    path_join(path, sizeof(path), tree, names[0]);
    write_file(path, "PSF\x01", 4);
    path_join(path, sizeof(path), tree, names[1]);
    write_file(path, big, sizeof(big));
    path_join(path, sizeof(path), tree, names[2]);
    write_file(path, "", 0);
    path_join(path, sizeof(path), tree, names[3]);
    write_file(path, "hello", 5);
    path_join(path, sizeof(path), tree, "PSP/SYSTEM/EMPTYDIR");
    CHECK(nk_platform_mkdir_p(path), "an empty folder for the round trip");

    CHECK(nk_zip_write_folder(tree, zip, 0x5964u, 0x7A00u, &entries, &bytes, &err) == NK_ZIP_OK,
          "a save tree is written to a ZIP");
    /* PSP, PSP/GAME, PSP/SAVEDATA, the save folder, PSP/SYSTEM, its empty
       folder, and four files. */
    CHECK(entries == 10u && bytes == 4u + sizeof(big) + 0u + 5u, "every file and folder went in");
    CHECK(nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK && reader != NULL,
          "the written ZIP opens");
    if (reader) {
        size_t files = 0;
        for (size_t i = 0; i < nk_zip_reader_count(reader); ++i) {
            NkZipEntryInfo info;
            CHECK(nk_zip_reader_entry(reader, i, &info), "each entry is listed");
            CHECK(strncmp(info.name, "PSP/", 4) == 0, "every name is relative to the tree");
            CHECK(strchr(info.name, '\\') == NULL, "names use forward slashes");
            if (!info.is_folder) ++files;
        }
        CHECK(files == 4u, "four files are listed");
        CHECK(nk_zip_reader_verify(reader, &err) == NK_ZIP_OK, "every CRC matches");
        CHECK(nk_platform_mkdir_p(out), "an output folder");
        CHECK(nk_zip_reader_extract(reader, out, &err) == NK_ZIP_OK, "the ZIP extracts");
        nk_zip_reader_close(reader);
        reader = NULL;
    }
    path_join(path, sizeof(path), out, names[0]);
    CHECK(file_equals(path, "PSF\x01", 4), "PARAM.SFO comes back byte for byte");
    path_join(path, sizeof(path), out, names[1]);
    CHECK(file_equals(path, big, sizeof(big)), "a 200 KB file comes back byte for byte");
    path_join(path, sizeof(path), out, names[2]);
    CHECK(file_equals(path, "", 0), "an empty file comes back empty");
    path_join(path, sizeof(path), out, names[3]);
    CHECK(file_equals(path, "hello", 5), "a UTF-8 name comes back with its bytes");
    path_join(path, sizeof(path), out, "PSP/SYSTEM/EMPTYDIR");
    CHECK(nk_platform_dir_exists(path) && folder_is_empty(path), "an empty folder comes back");

    /* The same tree makes the same bytes: names in order, one fixed time. */
    {
        static uint8_t first[300000], second[300000];
        char again[1024];
        size_t a, b;
        path_join(again, sizeof(again), root, "again.zip");
        CHECK(nk_zip_write_folder(tree, again, 0u, 0u, NULL, NULL, &err) == NK_ZIP_OK &&
                  nk_zip_write_folder(tree, zip, 0u, 0u, NULL, NULL, &err) == NK_ZIP_OK,
              "the tree is written twice");
        a = read_file(zip, first, sizeof(first));
        b = read_file(again, second, sizeof(second));
        CHECK(a == b && a != (size_t)-1 && memcmp(first, second, a) == 0,
              "two backups of one tree are the same bytes");
    }

    /* Extraction never overwrites: the second run meets the first's files. */
    CHECK(nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK, "the ZIP opens again");
    if (reader) {
        CHECK(nk_zip_reader_extract(reader, out, &err) == NK_ZIP_ERR_EXISTS,
              "a file already in the folder is refused, not overwritten");
        nk_zip_reader_close(reader);
    }
    printf("PASS: nk_zip round trip keeps every name, byte and folder\n");
}

static void set_time(const char *path, NkFileWriteTime when) {
    FILE *f = nk_fopen_utf8(path, "rb+");
    CHECK(f && nk_platform_set_file_write_time(f, when) && fclose(f) == 0, "a file gets a time");
}

static bool time_is(const char *path, NkFileWriteTime when) {
    NkFileWriteTime got = {0};
    FILE *f = nk_platform_open_regular_file(path);
    bool ok = f && nk_platform_file_write_time(f, &got);
    if (f) fclose(f);
    return ok && got.seconds == when.seconds && got.nanoseconds == when.nanoseconds;
}

/* #5626: every restored save got the time of the restore, so a game's list showed the wrong
   dates and could open on an old save. */
static void test_write_times(const char *root) {
    static uint8_t zip_bytes[4096];
    static const uint8_t ntfs[4] = {0x0Au, 0x00u, 0x20u, 0x00u};
    const NkFileWriteTime older = {1600000000, 0u}, newer = {1700000501, 123456700u};
    const char *const names[] = {"PSP/SAVEDATA/A/PARAM.SFO", "PSP/SAVEDATA/B/PARAM.SFO"};
    char tree[1024], zip[1024], out[1024], path[1024];
    NkZipReader *reader = NULL;
    NkZipError err;
    size_t size, blocks = 0;
    path_join(tree, sizeof(tree), root, "times");
    path_join(zip, sizeof(zip), root, "times.zip");
    path_join(out, sizeof(out), root, "times-out");
    for (size_t i = 0; i < 2u; ++i) {
        path_join(path, sizeof(path), tree, names[i]);
        write_file(path, "PSF", 3);
        set_time(path, i == 0u ? older : newer);
    }
    CHECK(nk_zip_write_folder(tree, zip, 0x5964u, 0u, NULL, NULL, &err) == NK_ZIP_OK,
          "two saves with their own times are written");
    CHECK(nk_platform_mkdir_p(out), "an output folder");
    CHECK(nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK &&
              nk_zip_reader_extract(reader, out, &err) == NK_ZIP_OK, "they extract");
    nk_zip_reader_close(reader);
    path_join(path, sizeof(path), out, names[0]);
    CHECK(time_is(path, older), "the older save keeps its time");
    path_join(path, sizeof(path), out, names[1]);
    CHECK(time_is(path, newer), "the newer save keeps its time");

#if !defined(_WIN32) && !defined(_WIN64)
    /* Setting the time flushes the file, and a flush that fails (a full disk) drops the bytes. The
       extraction must still fail, not leave a cut-off save. */
    {
        struct rlimit before = {0}, none;
        NkZipStatus status;
        path_join(path, sizeof(path), root, "times-full");
        reader = NULL;
        const bool ready = nk_platform_mkdir_p(path) &&
            nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK &&
            getrlimit(RLIMIT_FSIZE, &before) == 0;
        CHECK(ready, "the archive opens again and the file size limit is read");
        if (!ready) {   /* without the old limit, setting one would cut every later write for good */
            nk_zip_reader_close(reader);
            return;
        }
        void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
        none = before;
        none.rlim_cur = 0;
        (void)setrlimit(RLIMIT_FSIZE, &none);
        status = nk_zip_reader_extract(reader, path, &err);
        (void)setrlimit(RLIMIT_FSIZE, &before);
        (void)signal(SIGXFSZ, handler);
        CHECK(status == NK_ZIP_ERR_IO, "a write lost while the time is set fails the extraction");
        nk_zip_reader_close(reader);
    }
#endif

    /* The times are read as untrusted input: a time block that claims more than its field holds
       and a field cut to nothing leave the file without a kept time, and it still extracts. */
    size = read_file(zip, zip_bytes, sizeof(zip_bytes));
    CHECK(size != (size_t)-1 && size > 4u, "the archive is read");
    for (size_t at = 0; size != (size_t)-1 && at + 36u <= size; ++at) {
        if (memcmp(zip_bytes + at, ntfs, sizeof(ntfs)) != 0) continue;
        if (blocks++ == 0u) zip_bytes[at + 10] = 0xFFu;           /* longer than the field */
        else memset(zip_bytes + at + 12, 0, 24);                   /* no time */
    }
    CHECK(blocks == 2u, "each file has one time block");
    path_join(zip, sizeof(zip), root, "times-bad.zip");
    path_join(out, sizeof(out), root, "times-bad-out");
    write_file(zip, zip_bytes, size);
    CHECK(nk_platform_mkdir_p(out), "an output folder");
    reader = NULL;
    CHECK(nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK &&
              nk_zip_reader_extract(reader, out, &err) == NK_ZIP_OK,
          "an archive without usable times extracts");
    nk_zip_reader_close(reader);
    for (size_t i = 0; i < 2u; ++i) {
        path_join(path, sizeof(path), out, names[i]);
        CHECK(file_equals(path, "PSF", 3) && !time_is(path, i == 0u ? older : newer),
              "a file without a kept time has the time of the restore");
    }
    printf("PASS: nk_zip keeps each file's own write time\n");
}

#if !defined(_WIN32) && !defined(_WIN64)
/* The archive's list of files has their times in it (#5626). A write of it that fails is still told as
   the archive's own failure, which a removal asks about (#5807), not as one of a save's. */
static void test_a_failed_file_list_is_the_archives(const char *root) {
    char save[1024], zip[1024], name[32];
    NkZipWriter *w = NULL;
    NkZipError err;
    struct rlimit before, less;
    path_join(save, sizeof(save), root, "list-save.bin");
    path_join(zip, sizeof(zip), root, "list.zip");
    write_file(save, "S", 1);
    CHECK(nk_zip_writer_open(&w, zip, 0x5964u, 0u, &err) == NK_ZIP_OK, "the writer opens");
    for (unsigned i = 0; i < 400u; ++i) {
        snprintf(name, sizeof(name), "F%05u", i);
        CHECK(nk_zip_writer_add_file(w, name, save, &err) == NK_ZIP_OK, "a save goes in");
    }
    void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
    CHECK(getrlimit(RLIMIT_FSIZE, &before) == 0, "the limit is read");
    less = before;
    /* Room for what the stream still holds of the saves, and for a part of the list. */
    less.rlim_cur = (rlim_t)nk_platform_get_file_size(zip) + 16384u;
    (void)setrlimit(RLIMIT_FSIZE, &less);
    const NkZipStatus status = nk_zip_writer_finish(w, &err);
    (void)setrlimit(RLIMIT_FSIZE, &before);
    (void)signal(SIGXFSZ, handler);
    CHECK(status == NK_ZIP_ERR_IO && err.output != NK_ZIP_OUTPUT_OK && err.entry[0] == 'F',
          "a list that can't be written is the archive's own failure");
}
#endif

/* A write that failed before the sync leaves only the stream's error flag, which the sync must not
   pass over, on Windows too (#5626 review). Reading a file opened for writing sets that flag. */
static void test_sync_reports_an_earlier_error(const char *root) {
    char path[1024];
    path_join(path, sizeof(path), root, "sync-error.bin");
    FILE *f = nk_fopen_utf8(path, "wb");
    CHECK(f && fputc('x', f) == 'x' && nk_platform_sync_file(f), "a written file syncs");
    CHECK(f && fgetc(f) == EOF && ferror(f), "the stream has an error");
    CHECK(f && !nk_platform_sync_file(f), "a stream with an error does not sync");
    if (f) fclose(f);
}

/* An archive's comment comes back as it was written, and changes neither its entries nor the digest
   of them. One that is too long is not written, and one that isn't text reads as none. */
static void test_comment(const char *root) {
    char tree[1024], zip[1024], path[1024], *longest;
    const char *const units[] = {"SAVE/A.BIN"};
    uint8_t before[32], after[32];
    NkZipReader *reader = NULL;
    NkZipError err;
    size_t entries = 0;
    path_join(tree, sizeof(tree), root, "comment");
    path_join(zip, sizeof(zip), root, "comment.zip");
    path_join(path, sizeof(path), tree, "SAVE/A.BIN");
    write_file(path, "a save", 6);
    CHECK(nk_zip_write_paths(tree, units, 1u, zip, 0u, 0u, &entries, NULL, &err) == NK_ZIP_OK &&
              nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK, "an archive without a comment");
    CHECK(strcmp(nk_zip_reader_comment(reader), "") == 0, "no comment reads as \"\"");
    CHECK(reader && nk_zip_reader_digest(reader, before, &err) == NK_ZIP_OK, "its digest");
    nk_zip_reader_close(reader);
    reader = NULL;
    CHECK(nk_zip_write_watched(tree, units, 1u, zip, 0u, 0u, "what this is\n", &entries, NULL, NULL,
                               &err) == NK_ZIP_OK && entries == 2u &&
              nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK, "an archive with a comment");
    CHECK(strcmp(nk_zip_reader_comment(reader), "what this is\n") == 0, "the comment comes back");
    CHECK(reader && nk_zip_reader_verify(reader, &err) == NK_ZIP_OK &&
              nk_zip_reader_digest(reader, after, &err) == NK_ZIP_OK &&
              memcmp(before, after, sizeof(before)) == 0, "the digest is of the entries alone");
    nk_zip_reader_close(reader);
    reader = NULL;

    longest = (char *)calloc(NK_ZIP_MAX_COMMENT + 2u, 1u);
    if (!longest) exit(1);
    memset(longest, 'c', NK_ZIP_MAX_COMMENT);
    CHECK(nk_zip_write_watched(tree, units, 1u, zip, 0u, 0u, longest, NULL, NULL, NULL, &err) ==
              NK_ZIP_OK && nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK &&
              strcmp(nk_zip_reader_comment(reader), longest) == 0, "the longest comment");
    nk_zip_reader_close(reader);
    reader = NULL;
    longest[NK_ZIP_MAX_COMMENT] = 'c';
    CHECK(remove(zip) == 0 &&
              nk_zip_write_watched(tree, units, 1u, zip, 0u, 0u, longest, NULL, NULL, NULL, &err) ==
                  NK_ZIP_ERR_ARGUMENT && nk_platform_path_missing(zip), "a longer one is refused");
    free(longest);
    {
        TItem items[] = {{"A.BIN", 0u, "a save", 6u, NULL, 0u, NULL, 0u}};
        static TZip z;
        tzip_build_ex(&z, items, 1u, "ab", false);
        z.buf[z.size - 2u] = 0u;
        CHECK(nk_zip_reader_open_memory(&reader, z.buf, z.size, &err) == NK_ZIP_OK &&
                  strcmp(nk_zip_reader_comment(reader), "") == 0, "a comment that isn't text");
        nk_zip_reader_close(reader);
    }
}

static void test_writer_refusals(const char *root) {
    char zip[1024];
    NkZipWriter *w = NULL;
    NkZipError err;
    path_join(zip, sizeof(zip), root, "dup.zip");
    CHECK(nk_zip_writer_open(&w, zip, 0u, 0u, &err) == NK_ZIP_OK, "writer opens");
    CHECK(nk_zip_writer_add_bytes(w, "SAVE/DATA.BIN", "a", 1, &err) == NK_ZIP_OK, "first name");
    CHECK(nk_zip_writer_add_bytes(w, "save/data.bin", "b", 1, &err) == NK_ZIP_OK,
          "a case duplicate is only found at the end");
    CHECK(nk_zip_writer_finish(w, &err) == NK_ZIP_ERR_NAME_DUPLICATE,
          "the writer refuses names Windows would merge");
    CHECK(!nk_platform_file_exists(zip), "a refused archive leaves no file");

    CHECK(nk_zip_writer_open(&w, zip, 0u, 0u, &err) == NK_ZIP_OK, "writer opens again");
    CHECK(nk_zip_writer_add_bytes(w, "../escape", "x", 1, &err) == NK_ZIP_ERR_NAME_PARENT,
          "the writer refuses a name that climbs out");
    CHECK(nk_zip_writer_add_bytes(w, "fine", "x", 1, &err) == NK_ZIP_ERR_NAME_PARENT,
          "after a failure every call returns it");
    CHECK(nk_zip_writer_finish(w, &err) == NK_ZIP_ERR_NAME_PARENT && !nk_platform_file_exists(zip),
          "finish reports the first failure and deletes the partial file");

    CHECK(nk_zip_writer_open(&w, zip, 0u, 0u, &err) == NK_ZIP_OK, "writer opens a third time");
    {
        NkZipStatus status = NK_ZIP_OK;
        char name[32];
        for (unsigned i = 0; i <= NK_ZIP_MAX_ENTRIES && status == NK_ZIP_OK; ++i) {
            snprintf(name, sizeof(name), "F%05u", i);
            status = nk_zip_writer_add_bytes(w, name, NULL, 0, &err);
        }
        CHECK(status == NK_ZIP_ERR_TOO_MANY_ENTRIES, "the writer stops at 4096 entries");
    }
    nk_zip_writer_discard(w);
    CHECK(!nk_platform_file_exists(zip), "discard deletes the partial file");

    /* A ZIP_IO about the archive's own file is told from one about a file that goes into it
       (#5807), also by the calls after it. */
    {
        char missing[1024];
        char inside[1100];
        path_join(missing, sizeof(missing), root, "not-there");
        path_join(inside, sizeof(inside), missing, "out.zip");
        CHECK(nk_zip_writer_open(&w, inside, 0u, 0u, &err) == NK_ZIP_ERR_IO && w == NULL &&
                  err.output == NK_ZIP_OUTPUT_FAILED,
              "an archive that cannot be made is the writer's own failure");
        CHECK(nk_zip_writer_open(&w, zip, 0u, 0u, &err) == NK_ZIP_OK &&
                  err.output == NK_ZIP_OUTPUT_OK, "writer opens a fourth time");
        CHECK(nk_zip_writer_add_file(w, "SAVE.BIN", missing, &err) == NK_ZIP_ERR_IO &&
                  err.output == NK_ZIP_OUTPUT_OK,
              "a file that cannot be read is not");
        CHECK(err.os_error != 0, "a refused input carries the host error");
        const int first_os_error = err.os_error;
        err.output = NK_ZIP_OUTPUT_FULL;
        CHECK(nk_zip_writer_finish(w, &err) == NK_ZIP_ERR_IO && err.output == NK_ZIP_OUTPUT_OK &&
                  err.os_error == first_os_error,
              "finish repeats whose failure it was");
    }
    printf("PASS: nk_zip writer refuses what the reader would refuse\n");
}

static void test_name_refusals(void) {
    char deep[600];
    char longest[NK_ZIP_MAX_NAME_BYTES + 8];
    size_t at = 0;
    expect_name("/etc/passwd", 0, NK_ZIP_ERR_NAME_ABSOLUTE, "absolute name");
    expect_name("PSP/../../escape.txt", 0, NK_ZIP_ERR_NAME_PARENT, "a .. folder");
    expect_name("../escape.txt", 0, NK_ZIP_ERR_NAME_PARENT, "a leading .. folder");
    expect_name("PSP/SAVEDATA/..", 0, NK_ZIP_ERR_NAME_PARENT, "a trailing .. folder");
    expect_name("C:/Windows/evil.dll", 0, NK_ZIP_ERR_NAME_DRIVE, "a drive letter");
    expect_name("c:evil", 0, NK_ZIP_ERR_NAME_DRIVE, "a drive-relative name");
    expect_name("PSP\\SAVEDATA\\x", 0, NK_ZIP_ERR_NAME_BACKSLASH, "backslashes");
    expect_name("..\\escape", 0, NK_ZIP_ERR_NAME_BACKSLASH, "a backslash .. name");
    expect_name("PSP//x", 0, NK_ZIP_ERR_NAME_EMPTY_SEGMENT, "an empty folder name");
    expect_name("PSP/./x", 0, NK_ZIP_ERR_NAME_DOT, "a . folder");
    expect_name("PSP/a\0b", 7, NK_ZIP_ERR_NAME_NUL, "a NUL byte");
    expect_name("PSP/CON", 0, NK_ZIP_ERR_NAME_RESERVED, "a device name");
    expect_name("PSP/nul.txt", 0, NK_ZIP_ERR_NAME_RESERVED, "a device name with an extension");
    expect_name("PSP/COM1", 0, NK_ZIP_ERR_NAME_RESERVED, "COM1");
    expect_name("PSP/CON .png", 0, NK_ZIP_ERR_NAME_RESERVED, "a device name with a blank before its extension");
    expect_name("PSP/com1  .txt", 0, NK_ZIP_ERR_NAME_RESERVED, "COM1 with blanks before its extension");
    expect_name("PSP/COM\xC2\xB9", 0, NK_ZIP_ERR_NAME_RESERVED, "COM with a superscript 1");
    expect_name("PSP/lpt\xC2\xB3.txt", 0, NK_ZIP_ERR_NAME_RESERVED,
                "LPT with a superscript 3 and an extension");
    expect_name("PSP/COM\xC2\xB4", 0, NK_ZIP_OK, "COM and an acute accent is a name");
    expect_name("PSP/a<b", 0, NK_ZIP_ERR_NAME_CHARACTER, "a < in a name");
    expect_name("PSP/file:stream", 0, NK_ZIP_ERR_NAME_CHARACTER, "an alternate data stream");
    expect_name("PSP/trailing.", 0, NK_ZIP_ERR_NAME_CHARACTER, "a trailing dot");
    expect_name("PSP/trailing ", 0, NK_ZIP_ERR_NAME_CHARACTER, "a trailing space");
    expect_name("PSP/\x01", 0, NK_ZIP_ERR_NAME_CHARACTER, "a control character");
    expect_name("PSP/\xFF\xFE", 0, NK_ZIP_ERR_NAME_ENCODING, "not UTF-8");
    expect_name("PSP/\xC0\xAF", 0, NK_ZIP_ERR_NAME_ENCODING, "an overlong '/'");
    expect_name("PSP/\xED\xA0\x80", 0, NK_ZIP_ERR_NAME_ENCODING, "a UTF-16 surrogate");
    for (unsigned i = 0; i < 33u; ++i) {
        deep[at++] = 'd';
        deep[at++] = '/';
    }
    deep[at++] = 'f';
    deep[at] = '\0';
    expect_name(deep, 0, NK_ZIP_ERR_NAME_TOO_DEEP, "34 levels");
    memset(longest, 'a', sizeof(longest));
    longest[NK_ZIP_MAX_NAME_BYTES + 1] = '\0';
    expect_name(longest, 0, NK_ZIP_ERR_NAME_TOO_LONG, "a name past the cap");
    {
        TItem item = k_save;
        TZip z;
        item.name = "";
        item.name_size = 0;
        /* name_size 0 means strlen: an empty name. */
        tzip_build(&z, &item, 1);
        expect_status(&z, NK_ZIP_ERR_NAME_EMPTY, "an empty name");
    }
    CHECK(nk_zip_check_name("PSP/SAVEDATA/ULUS12345SAVE00/PARAM.SFO", 38, NULL) == NK_ZIP_OK,
          "a PSP save name is fine");
    CHECK(nk_zip_check_name("CONFIG/console.txt", 18, NULL) == NK_ZIP_OK,
          "CONFIG and console are not device names");
    printf("PASS: nk_zip refuses every unsafe name with its own code\n");
}

static void test_duplicate_refusals(void) {
    TItem items[3] = {k_save, k_save, k_save};
    TZip z;
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "the same name twice");
    items[1].name = "psp/savedata/test00001data/data.bin";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "the same name in other case");
    items[0].name = "PSP/SAVEDATA/X";
    items[1].name = "psp/savedata/x/DATA.BIN";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_CONFLICT, "a file named like a folder");
    items[0].name = "PSP/SAVEDATA/X/";
    items[0].size = 0;
    items[0].data = "";
    items[1].name = "PSP/SAVEDATA/X";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "a folder entry and a file of one name");
    items[1].name = "PSP/SAVEDATA/X/DATA.BIN";
    items[2].name = "PSP/SAVEDATA/X-1/DATA.BIN";
    tzip_build(&z, items, 3);
    expect_status(&z, NK_ZIP_OK, "a folder, its file and a similar name are fine");
    /* Windows folds letters past ASCII too: e acute, Greek and Cyrillic in either case land
       on one file, and a file named like a folder in other case is that folder. */
    items[0] = k_save;
    items[1] = k_save;
    items[0].name = "PSP/SAVEDATA/X/\xC3\xA9.BIN";
    items[1].name = "PSP/SAVEDATA/X/\xC3\x89.BIN";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "e acute in either case");
    items[0].name = "PSP/SAVEDATA/X/\xCE\xA3\xCE\x91\xCE\x92.BIN";
    items[1].name = "PSP/SAVEDATA/X/\xCF\x82\xCE\xB1\xCE\xB2.BIN";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "Greek in either case, final sigma included");
    items[0].name = "PSP/SAVEDATA/\xD0\x94\xD0\x81";
    items[1].name = "PSP/SAVEDATA/\xD0\xB4\xD1\x91/DATA.BIN";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_CONFLICT, "a Cyrillic file named like a folder in other case");
    items[0].name = "PSP/SAVEDATA/X/\xC4\x80\xC5\xB8.BIN";
    items[1].name = "PSP/SAVEDATA/X/\xC4\x81\xC3\xBF.BIN";
    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_ERR_NAME_DUPLICATE, "Latin Extended-A and y diaeresis in either case");
    items[0].name = "PSP/SAVEDATA/X/\xC3\xA9.BIN";
    items[1].name = "PSP/SAVEDATA/X/\xC3\xA8.BIN";
    items[2].name = "PSP/SAVEDATA/X/E.BIN";
    tzip_build(&z, items, 3);
    expect_status(&z, NK_ZIP_OK, "e acute, e grave and a plain E are three names");
    printf("PASS: nk_zip refuses duplicate and case-duplicate names\n");
}

static void test_structure_refusals(const char *root) {
    TItem items[2] = {k_save, k_save};
    TZip z;
    items[1].name = "PSP/SAVEDATA/TEST00001DATA/PARAM.SFO";
    items[1].data = "PSF parameters";
    items[1].size = 14;

    tzip_build(&z, items, 2);
    expect_status(&z, NK_ZIP_OK, "the unmodified two-file archive");

    /* Method 8 (deflate), set as a real deflate entry would, in both headers. */
    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 8, 8u);
    put16(z.buf + z.central[0] + 10, 8u);
    expect_status(&z, NK_ZIP_ERR_METHOD, "a compressed entry");

    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 6, 1u);
    put16(z.buf + z.central[0] + 8, 1u);
    expect_status(&z, NK_ZIP_ERR_ENCRYPTED, "an encrypted entry");

    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 6, 8u);
    put16(z.buf + z.central[0] + 8, 8u);
    expect_status(&z, NK_ZIP_ERR_DATA_DESCRIPTOR, "a data descriptor");

    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 6, 2u);
    put16(z.buf + z.central[0] + 8, 2u);
    expect_status(&z, NK_ZIP_ERR_FLAGS, "an unknown flag");

    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 6, 0x0800u);
    put16(z.buf + z.central[0] + 8, 0x0800u);
    expect_status(&z, NK_ZIP_OK, "the UTF-8 name flag is fine");

    /* ZIP64: each marker, the extra field, and the end locator. */
    tzip_build(&z, items, 1);
    put16(z.buf + z.end + 10, 0xFFFFu);
    put16(z.buf + z.end + 8, 0xFFFFu);
    expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 entry-count marker");
    tzip_build(&z, items, 1);
    put32(z.buf + z.end + 16, 0xFFFFFFFFu);
    expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 offset marker");
    tzip_build(&z, items, 1);
    put32(z.buf + z.central[0] + 20, 0xFFFFFFFFu);
    put32(z.buf + z.central[0] + 24, 0xFFFFFFFFu);
    expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 size marker in an entry");
    {
        static const uint8_t extra[] = {0x01, 0x00, 0x08, 0x00, 1, 0, 0, 0, 0, 0, 0, 0};
        TItem z64 = items[0];
        z64.central_extra = extra;
        z64.central_extra_size = sizeof(extra);
        tzip_build(&z, &z64, 1);
        expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 extra field in the central entry");
        z64.central_extra = NULL;
        z64.central_extra_size = 0;
        z64.local_extra = extra;
        z64.local_extra_size = sizeof(extra);
        tzip_build(&z, &z64, 1);
        expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 extra field in the local header");
    }
    tzip_build_ex(&z, items, 1, NULL, true);
    expect_status(&z, NK_ZIP_ERR_ZIP64, "a ZIP64 end locator");
    {
        /* Another extra field (an extended timestamp) is read past. */
        static const uint8_t stamp[] = {0x55, 0x54, 0x05, 0x00, 1, 0x10, 0x20, 0x30, 0x40};
        TItem timed = items[0];
        timed.central_extra = stamp;
        timed.central_extra_size = sizeof(stamp);
        timed.local_extra = stamp;
        timed.local_extra_size = sizeof(stamp);
        tzip_build(&z, &timed, 1);
        expect_status(&z, NK_ZIP_OK, "an extended-timestamp extra field is fine");
    }

    tzip_build(&z, items, 1);
    put16(z.buf + z.end + 4, 1u);
    expect_status(&z, NK_ZIP_ERR_MULTI_DISK, "a second disk");
    tzip_build(&z, items, 1);
    put16(z.buf + z.central[0] + 34, 1u);
    expect_status(&z, NK_ZIP_ERR_MULTI_DISK, "an entry on another disk");

    /* Local header against central entry: name, CRC, size, flags. */
    tzip_build(&z, items, 1);
    z.buf[z.local[0] + 30 + 4] = 'X';
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "a local name that differs");
    tzip_build(&z, items, 1);
    put32(z.buf + z.local[0] + 14, 0x12345678u);
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "a local CRC that differs");
    tzip_build(&z, items, 1);
    put32(z.buf + z.local[0] + 18, 9u);
    put32(z.buf + z.local[0] + 22, 9u);
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "local sizes that differ");
    tzip_build(&z, items, 1);
    put16(z.buf + z.local[0] + 6, 0x0800u);
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "local flags that differ");
    tzip_build(&z, items, 1);
    put32(z.buf + z.local[0], 0x08074b50u);
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "no local header where the entry points");

    /* Sizes. */
    tzip_build(&z, items, 1);
    put32(z.buf + z.central[0] + 20, 9u);
    expect_status(&z, NK_ZIP_ERR_SIZE_MISMATCH, "stored sizes that differ");
    {
        TItem folder = items[0];
        folder.name = "PSP/SAVEDATA/";
        tzip_build(&z, &folder, 1);
        expect_status(&z, NK_ZIP_ERR_SIZE_MISMATCH, "a folder holding data");
    }

    /* CRC: the archive opens, and verify and extract refuse it with nothing written. */
    tzip_build(&z, items, 2);
    z.buf[z.data[1] + 3] ^= 0x20u;
    expect_status(&z, NK_ZIP_ERR_CRC, "a damaged byte");
    {
        char out[1024], zip[1024];
        NkZipReader *reader = NULL;
        NkZipError err;
        FILE *f;
        path_join(out, sizeof(out), root, "crc-out");
        path_join(zip, sizeof(zip), root, "crc.zip");
        f = nk_fopen_utf8(zip, "wb");
        CHECK(f && fwrite(z.buf, 1, z.size, f) == z.size && fclose(f) == 0,
              "the damaged archive is on disk");
        CHECK(nk_platform_mkdir_p(out), "an output folder");
        CHECK(nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK,
              "a damaged byte is not found until the data is read");
        if (reader) {
            CHECK(nk_zip_reader_extract(reader, out, &err) == NK_ZIP_ERR_CRC &&
                      strcmp(err.entry, "PSP/SAVEDATA/TEST00001DATA/PARAM.SFO") == 0,
                  "extract names the damaged file");
            nk_zip_reader_close(reader);
        }
        CHECK(folder_is_empty(out), "nothing was written before the CRC check");
    }

    /* Truncated, and the end record. */
    tzip_build(&z, items, 2);
    z.size -= 1;
    expect_status(&z, NK_ZIP_ERR_END_RECORD, "one byte cut from the end");
    tzip_build(&z, items, 2);
    z.size = z.central_offset + 10;
    expect_status(&z, NK_ZIP_ERR_NOT_ZIP, "cut inside the central directory");
    tzip_build(&z, items, 2);
    z.size = 21;
    expect_status(&z, NK_ZIP_ERR_NOT_ZIP, "shorter than an end record");
    tzip_build_ex(&z, items, 2, "a comment for the archive", false);
    expect_status(&z, NK_ZIP_OK, "an archive comment is fine");
    {
        /* A comment that holds a second, matching end record. */
        char fake[23];
        memset(fake, 'c', sizeof(fake));
        put32((uint8_t *)fake + 0, 0x06054b50u);
        fake[20] = 0;
        fake[21] = 0;
        fake[22] = '\0';
        tzip_build_ex(&z, items, 2, NULL, false);
        put16(z.buf + z.end + 20, 22u);
        memcpy(z.buf + z.size, fake, 22);
        z.size += 22;
        expect_status(&z, NK_ZIP_ERR_END_RECORD, "two end records");
    }

    /* The central directory where the end record says. */
    tzip_build(&z, items, 2);
    put32(z.buf + z.end + 16, (uint32_t)z.central_offset - 1u);
    expect_status(&z, NK_ZIP_ERR_CENTRAL_DIRECTORY, "a central directory off by one");
    tzip_build(&z, items, 2);
    put16(z.buf + z.end + 8, 3u);
    put16(z.buf + z.end + 10, 3u);
    expect_status(&z, NK_ZIP_ERR_CENTRAL_DIRECTORY, "more entries than the directory holds");
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[1], 0x01020304u);
    expect_status(&z, NK_ZIP_ERR_CENTRAL_DIRECTORY, "a damaged central signature");

    /* Offsets past the end of their area. */
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[1] + 42, 0x7FFFFFF0u);
    expect_status(&z, NK_ZIP_ERR_OFFSET, "a local header past the end");
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[1] + 42, (uint32_t)z.central_offset - 20u);
    expect_status(&z, NK_ZIP_ERR_OFFSET, "a local header running into the directory");
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[1] + 20, 0x01000000u);
    put32(z.buf + z.central[1] + 24, 0x01000000u);
    put32(z.buf + z.local[1] + 18, 0x01000000u);
    put32(z.buf + z.local[1] + 22, 0x01000000u);
    expect_status(&z, NK_ZIP_ERR_OFFSET, "data past the end of the archive");

    /* Overlap: the first entry's data runs over the second's header. */
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[0] + 20, items[0].size + 12u);
    put32(z.buf + z.central[0] + 24, items[0].size + 12u);
    put32(z.buf + z.local[0] + 18, items[0].size + 12u);
    put32(z.buf + z.local[0] + 22, items[0].size + 12u);
    expect_status(&z, NK_ZIP_ERR_OVERLAP, "two entries sharing bytes");
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[1] + 42, (uint32_t)z.local[0]);
    expect_status(&z, NK_ZIP_ERR_LOCAL_MISMATCH, "two entries pointing at one header");

    /* The caps. */
    tzip_build(&z, items, 2);
    put16(z.buf + z.end + 8, (uint16_t)(NK_ZIP_MAX_ENTRIES + 1u));
    put16(z.buf + z.end + 10, (uint16_t)(NK_ZIP_MAX_ENTRIES + 1u));
    expect_status(&z, NK_ZIP_ERR_TOO_MANY_ENTRIES, "4097 entries");
    tzip_build(&z, items, 2);
    put32(z.buf + z.central[0] + 20, 0x10000000u);
    put32(z.buf + z.central[0] + 24, 0x10000000u);
    put32(z.buf + z.central[1] + 20, 0x10000001u);
    put32(z.buf + z.central[1] + 24, 0x10000001u);
    expect_status(&z, NK_ZIP_ERR_TOO_LARGE, "files adding up past 512 MiB");

    /* Not a ZIP at all. */
    memset(&z, 0, sizeof(z));
    memset(z.buf, 'x', 4096);
    z.size = 4096;
    expect_status(&z, NK_ZIP_ERR_NOT_ZIP, "4 KB of text");
    {
        NkZipReader *reader = (NkZipReader *)1;
        CHECK(nk_zip_reader_open_memory(&reader, NULL, 0, NULL) == NK_ZIP_ERR_NOT_ZIP &&
                  reader == NULL,
              "an empty buffer is refused and no reader is handed out");
    }
    printf("PASS: nk_zip refuses every damaged or unsupported archive with its own code\n");
}

/* nk_zip_folder_state: only a folder that lists whole with nothing in it is empty. */
static void test_folder_state(const char *root) {
    char folder[1200];
    char file[1300];
    snprintf(folder, sizeof(folder), "%s%cstate", root, nk_platform_path_separator());
    CHECK(nk_zip_folder_state(folder) == NK_ZIP_FOLDER_UNREADABLE, "a missing folder is unreadable");
    CHECK(nk_platform_mkdir_p(folder), "make the folder");
    CHECK(nk_zip_folder_state(folder) == NK_ZIP_FOLDER_EMPTY, "an empty folder is empty");
    snprintf(file, sizeof(file), "%s%cone.bin", folder, nk_platform_path_separator());
    {
        FILE *f = nk_fopen_utf8(file, "wb");
        CHECK(f != NULL, "make a file");
        if (f) fclose(f);
    }
    CHECK(nk_zip_folder_state(folder) == NK_ZIP_FOLDER_HAS_ENTRIES, "a file is an entry");
    printf("PASS: nk_zip folder state: missing, empty, with an entry\n");
}

/* One entry with any method, flags and packed bytes; the local header's CRC and
   sizes zero when asked (a data descriptor's form; no descriptor is written:
   the reader takes the central directory's values and never reads one). */
static void tzip_build_packed(TZip *z, uint16_t method, uint16_t flags, const uint8_t *packed,
                              uint32_t packed_size, uint32_t size, uint32_t crc, bool zero_local) {
    static const char name[] = "TEXTURES/textures.ini";
    uint8_t h[46];
    memset(z, 0, sizeof(*z));
    memset(h, 0, sizeof(h));
    put32(h, 0x04034b50u);
    put16(h + 4, 20u);
    put16(h + 6, flags);
    put16(h + 8, method);
    if (!zero_local) {
        put32(h + 14, crc);
        put32(h + 18, packed_size);
        put32(h + 22, size);
    }
    put16(h + 26, (uint16_t)(sizeof(name) - 1u));
    tzip_bytes(z, h, 30);
    tzip_bytes(z, name, sizeof(name) - 1u);
    z->data[0] = z->size;
    tzip_bytes(z, packed, packed_size);
    z->central_offset = z->size;
    z->central[0] = z->size;
    memset(h, 0, sizeof(h));
    put32(h, 0x02014b50u);
    put16(h + 4, 20u);
    put16(h + 6, 20u);
    put16(h + 8, flags);
    put16(h + 10, method);
    put32(h + 16, crc);
    put32(h + 20, packed_size);
    put32(h + 24, size);
    put16(h + 28, (uint16_t)(sizeof(name) - 1u));
    tzip_bytes(z, h, 46);
    tzip_bytes(z, name, sizeof(name) - 1u);
    z->end = z->size;
    memset(h, 0, sizeof(h));
    put32(h, 0x06054b50u);
    put16(h + 8, 1u);
    put16(h + 10, 1u);
    put32(h + 12, (uint32_t)(z->end - z->central_offset));
    put32(h + 16, (uint32_t)z->central_offset);
    tzip_bytes(z, h, 22);
}

/* Opens with `options`, then reads every entry; the first failure is returned. */
static NkZipStatus tzip_open_with(const TZip *z, const NkZipReadOptions *options, uint8_t *out,
                                  size_t cap, size_t *got) {
    NkZipReader *reader = NULL;
    NkZipError err;
    NkZipStatus status = nk_zip_reader_open_memory_with(&reader, z->buf, z->size, options, &err);
    if (got) *got = 0;
    for (size_t i = 0; status == NK_ZIP_OK && i < nk_zip_reader_count(reader); ++i) {
        NkZipEntryInfo info;
        if (!nk_zip_reader_entry(reader, i, &info) || info.size > cap) {
            nk_zip_reader_close(reader);
            return NK_ZIP_STATUS_COUNT;
        }
        status = nk_zip_reader_read(reader, i, out, cap, &err);
        if (status == NK_ZIP_OK && got) *got = info.size;
    }
    if (status != NK_ZIP_OK) CHECK(err.status == status, "the error says the status returned");
    nk_zip_reader_close(reader);
    return status;
}

/* Archives other programs made (NkZipReadOptions, texture packs #1880): DEFLATE,
   its level bits, data descriptors and the caller's caps; nothing changes
   without options. The DEFLATE stream is zlib's (level 9, raw) of the text. */
static void test_read_options(void) {
    static const char plain[] = "save bytes save bytes save bytes save bytes";
    static const uint8_t deflated[] = {0x2b, 0x4e, 0x2c, 0x4b, 0x55, 0x48, 0xaa, 0x2c,
                                       0x49, 0x2d, 0x56, 0x28, 0x26, 0xc0, 0x04, 0x00};
    const uint32_t size = (uint32_t)(sizeof(plain) - 1u);
    const uint32_t crc = nk_zip_crc32(0u, plain, size);
    NkZipReadOptions deflate = {0, 0, true, false};
    NkZipReadOptions both = {0, 0, true, true};
    uint8_t out[128];
    size_t got = 0;
    uint8_t bad[sizeof(deflated)];
    TZip z;

    CHECK(crc == 0x372638cfu, "the fixture's CRC-32");
    tzip_build_packed(&z, 8u, 0u, deflated, sizeof(deflated), size, crc, false);
    expect_status(&z, NK_ZIP_ERR_METHOD, "DEFLATE without options");
    CHECK(tzip_open_with(&z, NULL, out, sizeof(out), &got) == NK_ZIP_ERR_METHOD,
          "DEFLATE with no options given");
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_OK && got == size &&
              memcmp(out, plain, size) == 0,
          "a DEFLATE entry unpacks to its text");
    {
        NkZipReader *reader = NULL;
        CHECK(nk_zip_reader_open_memory_with(&reader, z.buf, z.size, &deflate, NULL) == NK_ZIP_OK &&
                  nk_zip_reader_verify(reader, NULL) == NK_ZIP_OK,
              "verify unpacks and checks a DEFLATE entry");
        nk_zip_reader_close(reader);
    }
    tzip_build_packed(&z, 8u, 2u, deflated, sizeof(deflated), size, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_OK,
          "the DEFLATE level bits on a DEFLATE entry");
    tzip_build_packed(&z, 0u, 2u, (const uint8_t *)plain, size, size, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_FLAGS,
          "the DEFLATE level bits on a stored entry");
    tzip_build_packed(&z, 12u, 0u, deflated, sizeof(deflated), size, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_METHOD,
          "another method (bzip2) stays refused");
    tzip_build_packed(&z, 8u, 0u, deflated, sizeof(deflated), size, crc ^ 1u, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_CRC,
          "a DEFLATE entry whose CRC does not match");
    tzip_build_packed(&z, 8u, 0u, deflated, sizeof(deflated), size + 1u, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_SIZE_MISMATCH,
          "a stream that ends short of its declared size");
    tzip_build_packed(&z, 8u, 0u, deflated, sizeof(deflated), size - 1u, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_SIZE_MISMATCH,
          "a stream that runs past its declared size");
    {
        /* 1,000 bytes declared, a stored block of 1,100, then a reserved block: the unpacking stops
           at the declared size (ZIP_SIZE_MISMATCH); going on would reach the bad block (ZIP_INFLATE). */
        uint8_t over[5 + 1100 + 1];
        uint8_t big[1100];
        memset(over, 'z', sizeof(over));
        over[0] = 0u;
        put16(over + 1, 1100u);
        put16(over + 3, (uint16_t)~1100u);
        over[5 + 1100] = 0x07u;
        memset(big, 'z', sizeof(big));
        tzip_build_packed(&z, 8u, 0u, over, sizeof(over), 1000u, nk_zip_crc32(0u, big, 1000u), false);
        CHECK(tzip_open_with(&z, &deflate, big, sizeof(big), &got) == NK_ZIP_ERR_SIZE_MISMATCH,
              "unpacking stops at the declared size");
        /* One byte declared, packed behind empty stored blocks: at most 1 + 1/8 + 64 packed bytes
           are taken (11 empty blocks and the final one, 61 bytes), 13 empty blocks (71) are refused
           at open, and so is 10,000 bytes of them. */
        static const unsigned kEmpties[3] = {11u, 13u, 2000u};
        for (int k = 0; k < 3; ++k) {
            uint8_t *blocks = (uint8_t *)calloc(1, kEmpties[k] * 5u + 6u);
            size_t bn = 0;
            for (unsigned b = 0; b < kEmpties[k]; ++b) { blocks[bn + 3] = 0xffu; blocks[bn + 4] = 0xffu; bn += 5u; }
            blocks[bn] = 1u; blocks[bn + 1] = 1u; blocks[bn + 2] = 0u; blocks[bn + 3] = 0xfeu; blocks[bn + 4] = 0xffu;
            blocks[bn + 5] = 'x';
            tzip_build_packed(&z, 8u, 0u, blocks, (uint32_t)(bn + 6u), 1u, nk_zip_crc32(0u, "x", 1u), false);
            const NkZipStatus st = tzip_open_with(&z, &deflate, out, sizeof(out), &got);
            if (k == 0)
                CHECK(st == NK_ZIP_OK && got == 1u && out[0] == 'x', "one byte behind 11 empty DEFLATE blocks is read");
            else
                CHECK(st == NK_ZIP_ERR_SIZE_MISMATCH, "one byte behind 13 or more empty DEFLATE blocks is refused");
            free(blocks);
        }
    }
    memcpy(bad, deflated, sizeof(bad));
    bad[0] = 0x07u; /* final block, type 3: reserved */
    tzip_build_packed(&z, 8u, 0u, bad, sizeof(bad), size, crc, false);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_INFLATE,
          "a damaged DEFLATE stream");

    /* Data descriptors: the local header's CRC and sizes left zero. */
    tzip_build_packed(&z, 8u, 8u, deflated, sizeof(deflated), size, crc, true);
    CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_ERR_DATA_DESCRIPTOR,
          "a data descriptor without the option");
    CHECK(tzip_open_with(&z, &both, out, sizeof(out), &got) == NK_ZIP_OK && got == size &&
              memcmp(out, plain, size) == 0,
          "a data descriptor with the option");
    tzip_build_packed(&z, 8u, 8u, deflated, sizeof(deflated), size, crc, false);
    CHECK(tzip_open_with(&z, &both, out, sizeof(out), &got) == NK_ZIP_OK,
          "a data descriptor whose local header has the values too");
    tzip_build_packed(&z, 8u, 8u, deflated, sizeof(deflated), size, crc, false);
    put32(z.buf + 14, crc ^ 1u);
    CHECK(tzip_open_with(&z, &both, out, sizeof(out), &got) == NK_ZIP_ERR_LOCAL_MISMATCH,
          "a data descriptor whose local header disagrees");
    tzip_build_packed(&z, 8u, 0u, deflated, sizeof(deflated), size, crc, false);
    put16(z.buf + 8, 0u);
    CHECK(tzip_open_with(&z, &both, out, sizeof(out), &got) == NK_ZIP_ERR_LOCAL_MISMATCH,
          "a local header with another method");

    /* The caller's caps. */
    {
        TItem items[2] = {k_save, k_save};
        NkZipReadOptions one = {1u, 0, false, false};
        NkZipReadOptions small = {0, 5u, false, false};
        items[1].name = "PSP/SAVEDATA/TEST00001DATA/PARAM.SFO";
        tzip_build(&z, items, 2);
        CHECK(tzip_open_with(&z, &one, out, sizeof(out), &got) == NK_ZIP_ERR_TOO_MANY_ENTRIES,
              "an entry cap of one");
        CHECK(tzip_open_with(&z, &small, out, sizeof(out), &got) == NK_ZIP_ERR_TOO_LARGE,
              "a total cap of five bytes");
        CHECK(tzip_open_with(&z, &deflate, out, sizeof(out), &got) == NK_ZIP_OK,
              "stored entries with DEFLATE allowed");
    }
    printf("PASS: nk_zip read options (DEFLATE, level bits, data descriptors, caps)\n");
}

static void test_status_words(void) {
    for (int i = 0; i < (int)NK_ZIP_STATUS_COUNT; ++i) {
        const char *code = nk_zip_status_code((NkZipStatus)i);
        const char *message = nk_zip_status_message((NkZipStatus)i);
        CHECK(strncmp(code, "ZIP_", 4) == 0 && message[0] != '\0', "every status has words");
        for (int j = 0; j < i; ++j) {
            CHECK(strcmp(code, nk_zip_status_code((NkZipStatus)j)) != 0, "codes are distinct");
            CHECK(strcmp(message, nk_zip_status_message((NkZipStatus)j)) != 0,
                  "messages are distinct");
        }
    }
    /* The caps and the methods read are each caller's (a texture pack takes 65534 entries,
       gigabytes and DEFLATE), so the words for them name no number and no one kind of archive. */
    {
        const NkZipStatus caller_set[] = {NK_ZIP_ERR_TOO_MANY_ENTRIES, NK_ZIP_ERR_TOO_LARGE,
                                          NK_ZIP_ERR_METHOD};
        for (size_t i = 0; i < sizeof(caller_set) / sizeof(caller_set[0]); ++i) {
            const char *message = nk_zip_status_message(caller_set[i]);
            CHECK(strpbrk(message, "0123456789") == NULL && strstr(message, "backup") == NULL,
                  "a cap or method the caller sets is worded for every reader");
        }
    }
    CHECK(strcmp(nk_zip_status_code(NK_ZIP_STATUS_COUNT), "ZIP_UNKNOWN") == 0,
          "an unknown status has a code");
    CHECK(nk_zip_crc32(0u, "123456789", 9) == 0xCBF43926u, "the CRC-32 check value");
    printf("PASS: nk_zip status codes and messages are distinct; CRC-32 check value\n");
}

/* Local headers nested in one another's extra fields (the Fable review of
   a7dd986554a0, S-2): 65,534 empty entries whose headers sit 38 bytes apart,
   each declaring a 65,535-byte extra field (one block) that covers every header
   after it. Every check of one header passes, so only the overlap refuses the
   archive. When each header's name and extra field were read before the
   overlap was looked at, a 5.8 MiB file cost 4.3 GB of reads and 65,534 reads
   of 64 KiB. The entries are now taken in file order, and one that starts
   inside the one before it is refused before its header is read: the archive
   is read about once. The last header's name is wrong, so a reader that still
   checked every header first would report that (ZIP_LOCAL_MISMATCH) instead
   of the second entry's overlap. */
static void test_nested_local_headers(const char *root) {
    const size_t n = NK_ZIP_READ_MAX_ENTRIES;
    const size_t step = 38u;
    const size_t extra = 65535u;
    const size_t central_offset = step * (n - 1u) + 30u + 4u + extra;
    const size_t central_size = n * (46u + 4u);
    const size_t size = central_offset + central_size + 22u;
    uint8_t *buf = (uint8_t *)calloc(size, 1u);
    char path[1100], what[200];
    if (!buf) {
        CHECK(false, "nested local headers: no memory for the archive");
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        uint8_t *p = buf + step * i;
        uint8_t *c = buf + central_offset + i * 50u;
        char name[5];
        snprintf(name, sizeof(name), "%04x", (unsigned)i);
        put32(p, 0x04034b50u);
        put16(p + 4, 10u);
        put16(p + 26, 4u);
        put16(p + 28, (uint16_t)extra);
        memcpy(p + 30, name, 4u);
        put16(p + 34, 0x4141u);
        put16(p + 36, (uint16_t)(extra - 4u));
        put32(c, 0x02014b50u);
        put16(c + 4, 20u);
        put16(c + 6, 10u);
        put16(c + 28, 4u);
        put32(c + 42, (uint32_t)(step * i));
        memcpy(c + 46, name, 4u);
    }
    buf[step * (n - 1u) + 30u] = 'z';
    {
        uint8_t *e = buf + central_offset + central_size;
        put32(e, 0x06054b50u);
        put16(e + 8, (uint16_t)n);
        put16(e + 10, (uint16_t)n);
        put32(e + 12, (uint32_t)central_size);
        put32(e + 16, (uint32_t)central_offset);
    }
    path_join(path, sizeof(path), root, "nested.zip");
    write_file(path, buf, size);
    free(buf);
    {
        NkZipReadOptions options = {n, 0, false, false};
        NkZipReader *reader = NULL;
        NkZipError err;
        NkZipStatus status;
#if defined(NK_TEST_WRAP_FREAD)
        s_fread_calls = 0;
        s_fread_bytes = 0;
        s_fread_counting = true;
#endif
        status = nk_zip_reader_open_file_with(&reader, path, &options, &err);
#if defined(NK_TEST_WRAP_FREAD)
        s_fread_counting = false;
#endif
        snprintf(what, sizeof(what), "%zu nested local headers (%.1f MiB): %s", n,
                 size / 1048576.0, nk_zip_status_code(status));
        CHECK(status == NK_ZIP_ERR_OVERLAP && reader == NULL && strcmp(err.entry, "0001") == 0,
              what);
#if defined(NK_TEST_WRAP_FREAD)
        /* The archive is read about once: the end record, the central directory and the
           first entry's header, 4 reads and a little over the directory's size. A reader
           that read the nested headers first would make 131,000 reads and 4.3 GB. The
           bounds (16 reads, the archive's own size) sit far from both. */
        snprintf(what, sizeof(what),
                 "%zu nested local headers refused after %lu reads of %.1f MiB (archive %.1f MiB)",
                 n, s_fread_calls, (double)s_fread_bytes / 1048576.0, size / 1048576.0);
        CHECK(s_fread_calls <= 16u && s_fread_bytes <= (uint64_t)size, what);
        /* A count of zero would pass the bounds above without measuring anything: the
           reader no longer reads through fread, so the wrap in this file (and the link
           option -Wl,--wrap=fread) must move to the call it uses. */
        CHECK(s_fread_calls >= 1u && s_fread_bytes >= 1u,
              "the nested-header count saw no fread: the reader reads another way, "
              "so move this test's wrap to that call");
#else
        snprintf(what, sizeof(what), "%zu nested local headers (%.1f MiB): %s", n,
                 size / 1048576.0, nk_zip_status_code(status));
        printf("SKIP nk_zip read count of the nested headers: built without NK_TEST_WRAP_FREAD "
               "(a linker with -Wl,--wrap=fread)\n");
#endif
        printf("nk_zip: %s\n", what);
        if (reader) nk_zip_reader_close(reader);
    }
}

/* ---- Chosen paths: one listing for the paths of a folder ---- */

#define MANY_FILES 300u

typedef struct {
    char names[MANY_FILES + 2u][40];
    const char *paths[MANY_FILES + 2u];
    size_t count;
} ManyPaths;

static void many_add(ManyPaths *many, const char *tree, const char *name) {
    char path[1024];
    snprintf(many->names[many->count], sizeof(many->names[0]), "%s", name);
    many->paths[many->count] = many->names[many->count];
    path_join(path, sizeof(path), tree, name);
    write_file(path, name, strlen(name));
    ++many->count;
}

typedef struct {
    const char *path;       /* written at the first question, after the first listing */
    bool written;
} LateFile;

static bool write_late_file(void *ctx, uint64_t bytes) {
    LateFile *late = (LateFile *)ctx;
    (void)bytes;
    if (!late->written) write_file(late->path, "late", 4);
    late->written = true;
    return true;
}

typedef struct {
    const char *from, *to;
    unsigned chunks;        /* reads of the writing walk still to come */
    bool renamed;
} Respell;

static bool respell_after_writing(void *ctx, uint64_t bytes) {
    Respell *respell = (Respell *)ctx;
    if (bytes != 0u && respell->chunks > 0u && --respell->chunks == 0u) {
        respell->renamed = nk_rename_utf8(respell->from, respell->to) == 0;
    }
    return true;
}

/* A backup of a program that writes many files into its own folder chooses each of them. The
   folder is listed once for the walk, not once for each, and the archive and digest are those of
   the walk of the whole folder, which this listing has no part in. */
static void test_many_paths_of_one_folder(const char *root) {
    static ManyPaths many;
    static uint8_t chosen[1u << 20], whole[1u << 20];
    char tree[1024], zip[1024], all[1024], late[1024], name[40];
    NkZipReader *reader = NULL;
    NkZipError err;
    uint8_t digest[32], want[32], read_back[32];
    size_t entries = 0, measured = 0, a, b;
    uint64_t bytes = 0;

    many.count = 0u;
    path_join(tree, sizeof(tree), root, "many");
    path_join(zip, sizeof(zip), root, "many.zip");
    path_join(all, sizeof(all), root, "many-whole.zip");
    for (unsigned i = 0; i < MANY_FILES; ++i) {
        snprintf(name, sizeof(name), "PSP/GAME/COOL/f%03u.sav", i);
        many_add(&many, tree, name);
    }
    path_join(late, sizeof(late), tree, "PSP/GAME/COOL/sub/x.sav");
    write_file(late, "x", 1);
    many.paths[many.count++] = "PSP/GAME/COOL/sub";

    CHECK(nk_zip_write_paths(tree, many.paths, many.count, zip, 0u, 0u, &entries, NULL, &err) ==
                  NK_ZIP_OK &&
              nk_zip_write_folder(tree, all, 0u, 0u, NULL, NULL, &err) == NK_ZIP_OK,
          "the chosen paths and the whole folder are written");
    CHECK(entries == MANY_FILES + 5u, "each file, the folders above them and the folder below");
    a = read_file(zip, chosen, sizeof(chosen));
    b = read_file(all, whole, sizeof(whole));
    CHECK(a == b && a != (size_t)-1 && a < sizeof(chosen) && memcmp(chosen, whole, a) == 0,
          "the archive of the chosen paths has the bytes of the folder's");
    CHECK(nk_zip_paths_digest(tree, many.paths, many.count, digest, &err) == NK_ZIP_OK &&
              nk_zip_folder_digest(tree, want, &err) == NK_ZIP_OK &&
              nk_zip_reader_open_file(&reader, zip, &err) == NK_ZIP_OK &&
              nk_zip_reader_digest(reader, read_back, &err) == NK_ZIP_OK &&
              memcmp(digest, want, sizeof(want)) == 0 && memcmp(digest, read_back, sizeof(want)) == 0,
          "and its digest");
    nk_zip_reader_close(reader);
    CHECK(nk_zip_measure_paths(tree, many.paths, many.count, &measured, &bytes, NULL, &err) ==
                  NK_ZIP_OK && measured == entries,
          "the measure counts the same entries");

    /* A file that appears after the folder was listed is not in the listing the walk holds: one
       listing for each path would find it. The next walk lists the folder again. */
    path_join(late, sizeof(late), tree, "PSP/GAME/COOL/late.sav");
    many.paths[many.count] = "PSP/GAME/COOL/late.sav";
    {
        LateFile file = {late, false};
        const NkZipWatch watch = {write_late_file, &file};
        CHECK(nk_zip_measure_paths(tree, many.paths, many.count + 1u, NULL, NULL, &watch, &err) ==
                      NK_ZIP_ERR_ARGUMENT && strcmp(err.entry, "PSP/GAME/COOL/late.sav") == 0,
              "one listing serves the paths of a folder");
    }
    CHECK(nk_zip_measure_paths(tree, many.paths, many.count + 1u, NULL, NULL, NULL, &err) ==
              NK_ZIP_OK, "the next walk lists it again");

    /* The second look after writing has its own listing: a name spelled another way since the
       first one is not the chosen path, though a case-insensitive disk still opens it. */
    {
        char from[1024], to[1024];
        path_join(from, sizeof(from), tree, "PSP/GAME/COOL/f000.sav");
        path_join(to, sizeof(to), tree, "PSP/GAME/COOL/F000.SAV");
        Respell respell = {from, to, 2u, false};
        const NkZipWatch watch = {respell_after_writing, &respell};
        CHECK(nk_zip_write_watched(tree, many.paths, 2u, zip, 0u, 0u, NULL, NULL, NULL, &watch,
                                   &err) == NK_ZIP_ERR_ARGUMENT && respell.renamed &&
                  strcmp(err.entry, "PSP/GAME/COOL/f000.sav") == 0,
              "the second look lists the folder again");
    }
    printf("PASS: nk_zip holds one folder listing for one walk of its chosen paths\n");
}

/* A held listing answers only for its own folder, never for one above, below or beside it. */
static void test_each_folder_has_its_own_listing(const char *root) {
    char tree[1024], zip[1024], all[1024], path[1024];
    static uint8_t chosen[4096], whole[4096];
    const char *const files[] = {"A/Save.bin", "A/sub/Save.bin", "A/z.bin", "B/save.bin", "top.bin"};
    const char *const wrong[][2] = {{"A/Save.bin", "B/Save.bin"},        /* beside */
                                    {"A/sub/Save.bin", "A/z.bin/x"},     /* below a file */
                                    {"A/z.bin", "A/sub/z.bin"},          /* below */
                                    {"A/sub/Save.bin", "A/sub/z.bin"},   /* same folder */
                                    {"A/z.bin", "z.bin"}};               /* above */
    NkZipError err;
    size_t a, b;
    path_join(tree, sizeof(tree), root, "folders");
    path_join(zip, sizeof(zip), root, "folders.zip");
    path_join(all, sizeof(all), root, "folders-whole.zip");
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        path_join(path, sizeof(path), tree, files[i]);
        write_file(path, files[i], strlen(files[i]));
    }
    CHECK(nk_zip_write_paths(tree, files, 5u, zip, 0u, 0u, NULL, NULL, &err) == NK_ZIP_OK &&
              nk_zip_write_folder(tree, all, 0u, 0u, NULL, NULL, &err) == NK_ZIP_OK,
          "paths that leave a folder and come back to it");
    a = read_file(zip, chosen, sizeof(chosen));
    b = read_file(all, whole, sizeof(whole));
    CHECK(a == b && a != (size_t)-1 && a < sizeof(chosen) && memcmp(chosen, whole, a) == 0,
          "they have the bytes of the folder's archive");
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); ++i) {
        const NkZipStatus status = nk_zip_measure_paths(tree, wrong[i], 2u, NULL, NULL, NULL, &err);
        /* "A/z.bin/x": its folder is a file, which no listing reads. */
        CHECK(status == (i == 1u ? NK_ZIP_ERR_IO : NK_ZIP_ERR_ARGUMENT) &&
                  strcmp(err.entry, wrong[i][1]) == 0, wrong[i][1]);
    }
#if !defined(_WIN32) && !defined(_WIN64)
    {
        const char *const linked[] = {"A/Save.bin", "A/link.bin"};
        path_join(path, sizeof(path), tree, "A/link.bin");
        CHECK(symlink("Save.bin", path) == 0, "a link beside a file");
        CHECK(nk_zip_measure_paths(tree, linked, 2u, NULL, NULL, NULL, &err) ==
                  NK_ZIP_ERR_LEFT_OUT && strcmp(err.entry, "A/link.bin") == 0,
              "a held listing has no link in it");
    }
#endif
    printf("PASS: nk_zip asks each folder's own listing for its chosen paths\n");
}

/* The count itself, from the listing seam. */
static void test_listings_are_counted(const char *root) {
    static ManyPaths many;
    char tree[1024], zip[1024], name[40];
    NkZipError err;
    uint8_t digest[32];
    many.count = 0u;
    path_join(tree, sizeof(tree), root, "counted");
    path_join(zip, sizeof(zip), root, "counted.zip");
    for (unsigned i = 0; i < MANY_FILES; ++i) {
        snprintf(name, sizeof(name), "PSP/GAME/COOL/f%03u.sav", i);
        many_add(&many, tree, name);
    }
    nk_zip_test_fail(NK_ZIP_SEAM_LIST_FAIL, 0u);
    CHECK(nk_zip_measure_paths(tree, many.paths, many.count, NULL, NULL, NULL, &err) == NK_ZIP_OK &&
              nk_zip_test_calls(NK_ZIP_SEAM_LIST_FAIL) == 1u, "the measure lists the folder once");
    nk_zip_test_fail(NK_ZIP_SEAM_LIST_FAIL, 0u);
    CHECK(nk_zip_paths_digest(tree, many.paths, many.count, digest, &err) == NK_ZIP_OK &&
              nk_zip_test_calls(NK_ZIP_SEAM_LIST_FAIL) == 1u, "the digest lists it once");
    nk_zip_test_fail(NK_ZIP_SEAM_LIST_FAIL, 0u);
    CHECK(nk_zip_write_paths(tree, many.paths, many.count, zip, 0u, 0u, NULL, NULL, &err) ==
                  NK_ZIP_OK && nk_zip_test_calls(NK_ZIP_SEAM_LIST_FAIL) == 2u,
          "a backup lists it once to write and once to look again");
    nk_zip_test_reset();
    printf("PASS: nk_zip lists a folder of %u chosen files once for each walk\n", MANY_FILES);
}

int main(void) {
    char root[1024];
    native_test_create_root("nk_zip");
    snprintf(root, sizeof(root), "%s", native_test_get_root());
    test_status_words();
    test_round_trip(root);
    test_write_times(root);
#if !defined(_WIN32) && !defined(_WIN64)
    test_a_failed_file_list_is_the_archives(root);
#endif
    test_sync_reports_an_earlier_error(root);
    test_empty_entry_can_stop_confirmation(root);
    test_comment(root);
    test_writer_refusals(root);
    test_name_refusals();
    test_duplicate_refusals();
    test_structure_refusals(root);
    test_read_options();
    test_folder_state(root);
    test_many_paths_of_one_folder(root);
    test_each_folder_has_its_own_listing(root);
    test_listings_are_counted(root);
    test_nested_local_headers(root);
    if (g_failures) {
        fprintf(stderr, "%d of %d nk_zip checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("ALL NK ZIP TESTS PASSED (%d checks)\n", g_checks);
    return 0;
}
