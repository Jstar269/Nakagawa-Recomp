/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_xb.h"
#include "archive_vfs.h"
#include "nk_iso.h"
#include "nk_platform.h"
#include "setup_staging.h"
#include "native_test_isolation.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Scratch root for the files this test writes: the checkout's build/ by default, or
 * the BUILD_ROOT the Makefile passes as -DSR_SELFTEST_BUILD_ROOT, so a scratch run never
 * touches the checkout. */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <direct.h>
#include <windows.h>
#define test_rmdir _rmdir
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define test_rmdir rmdir
#endif

typedef struct {
    uint8_t *data;
    size_t size;
    size_t capacity;
} ByteBuffer;

typedef struct {
    const char *path;
    const uint8_t *data;
    size_t size;
    NkXbCompression compression;
} FixtureEntry;

static void write_file_bytes(const char *path, const void *data, size_t size);

/* Adversarial cases this host could not run. A run with any of them reports SKIP in its
 * summary instead of ALL ... PASSED, so a missing case is never counted as a pass. */
static unsigned g_skipped_cases;

static void capture_environment_value(const char *name, char *value,
                                      size_t value_size, bool *was_set) {
    const char *current = getenv(name);
    *was_set = current != NULL;
    if (current) {
        assert(strlen(current) < value_size);
        memcpy(value, current, strlen(current) + 1);
    } else {
        value[0] = '\0';
    }
}

static void set_environment_value(const char *name, const char *value) {
#if defined(_WIN32) || defined(_WIN64)
    assert(_putenv_s(name, value) == 0);
#else
    assert(setenv(name, value, 1) == 0);
#endif
}

static void restore_environment_value(const char *name, const char *value,
                                      bool was_set) {
#if defined(_WIN32) || defined(_WIN64)
    assert(_putenv_s(name, was_set ? value : "") == 0);
#else
    if (was_set) assert(setenv(name, value, 1) == 0);
    else assert(unsetenv(name) == 0);
#endif
}

static void buffer_reserve(ByteBuffer *buffer, size_t extra) {
    assert(extra <= SIZE_MAX - buffer->size);
    size_t required = buffer->size + extra;
    if (required <= buffer->capacity) return;
    size_t capacity = buffer->capacity ? buffer->capacity : 64;
    while (capacity < required) {
        assert(capacity <= SIZE_MAX / 2);
        capacity *= 2;
    }
    uint8_t *grown = (uint8_t *)realloc(buffer->data, capacity);
    assert(grown != NULL);
    buffer->data = grown;
    buffer->capacity = capacity;
}

static void buffer_append(ByteBuffer *buffer, const void *data, size_t size) {
    buffer_reserve(buffer, size);
    if (size > 0) memcpy(buffer->data + buffer->size, data, size);
    buffer->size += size;
}

static void buffer_u16(ByteBuffer *buffer, uint16_t value, bool big_endian) {
    uint8_t bytes[2] = {
        (uint8_t)(big_endian ? value >> 8 : value),
        (uint8_t)(big_endian ? value : value >> 8)
    };
    buffer_append(buffer, bytes, sizeof(bytes));
}

static void buffer_u32(ByteBuffer *buffer, uint32_t value, bool big_endian) {
    uint8_t bytes[4] = {
        (uint8_t)(big_endian ? value >> 24 : value),
        (uint8_t)(big_endian ? value >> 16 : value >> 8),
        (uint8_t)(big_endian ? value >> 8 : value >> 16),
        (uint8_t)(big_endian ? value : value >> 24)
    };
    buffer_append(buffer, bytes, sizeof(bytes));
}

static uint32_t read_le32_test(const uint8_t *data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint8_t sjis_hash_test(const uint8_t *data, size_t size) {
    uint8_t value = 0;
    for (size_t i = 0; i < size; i++) {
        value = (uint8_t)((((value & 0x7fu) << 1) | ((value & 0x80u) >> 7)) ^ data[i]);
    }
    return value;
}

static void pad4(ByteBuffer *buffer) {
    static const uint8_t zeros[4] = { 0, 0, 0, 0 };
    size_t padding = (4u - (buffer->size & 3u)) & 3u;
    buffer_append(buffer, zeros, padding);
}

static void append_lzs_body(ByteBuffer *out, const uint8_t *data, size_t size) {
    for (size_t offset = 0; offset < size;) {
        size_t chunk = size - offset;
        if (chunk > 64) chunk = 64;
        uint8_t control = (uint8_t)((chunk - 1) << 2);
        buffer_append(out, &control, 1);
        buffer_append(out, data + offset, chunk);
        offset += chunk;
    }
}

static uint16_t reverse_bits_test(uint16_t value, unsigned width) {
    uint16_t reversed = 0;
    for (unsigned i = 0; i < width; i++) {
        reversed = (uint16_t)((reversed << 1) | (value & 1u));
        value >>= 1;
    }
    return reversed;
}

static void append_huffman_body(ByteBuffer *out, const uint8_t *data, size_t size,
                                bool big_endian) {
    static const uint8_t zero_counts[7] = { 0, 0, 0, 0, 0, 0, 0 };
    uint8_t max_length = 9;
    buffer_append(out, &max_length, 1);
    buffer_append(out, zero_counts, sizeof(zero_counts));
    uint8_t count_8 = 254;
    buffer_append(out, &count_8, 1);
    for (unsigned symbol = 0; symbol < 254; symbol++) {
        uint8_t value = (uint8_t)symbol;
        buffer_append(out, &value, 1);
    }
    uint8_t count_9 = 4;
    const uint8_t tail_symbols[4] = { 254, 255, 254, 255 };
    buffer_append(out, &count_9, 1);
    buffer_append(out, tail_symbols, sizeof(tail_symbols));
    assert((out->size & 1u) == 0);

    uint64_t bits = 0;
    unsigned bit_count = 0;
    for (size_t i = 0; i < size; i++) {
        uint16_t code = data[i] < 254 ? data[i] : (uint16_t)(508 + (data[i] - 254));
        unsigned width = data[i] < 254 ? 8u : 9u;
        uint16_t reversed = reverse_bits_test(code, width);
        bits |= (uint64_t)reversed << bit_count;
        bit_count += width;
        while (bit_count >= 16) {
            buffer_u16(out, (uint16_t)(bits & 0xffffu), big_endian);
            bits >>= 16;
            bit_count -= 16;
        }
    }
    if (bit_count > 0) buffer_u16(out, (uint16_t)(bits & 0xffffu), big_endian);
}

static ByteBuffer encoded_payload(const FixtureEntry *entry, bool big_endian) {
    ByteBuffer body = { 0 };
    ByteBuffer payload = { 0 };
    if (entry->compression == NK_XB_COMPRESSION_NONE) {
        buffer_append(&payload, entry->data, entry->size);
        pad4(&payload);
        return payload;
    }

    if (entry->compression == NK_XB_COMPRESSION_LZS) {
        append_lzs_body(&body, entry->data, entry->size);
    } else if (entry->compression == NK_XB_COMPRESSION_HUFFMAN) {
        append_huffman_body(&body, entry->data, entry->size, big_endian);
    } else {
        ByteBuffer lzs = { 0 };
        append_lzs_body(&lzs, entry->data, entry->size);
        ByteBuffer inner = { 0 };
        buffer_u32(&inner, (uint32_t)entry->size, big_endian);
        buffer_u32(&inner, (uint32_t)lzs.size, big_endian);
        buffer_append(&inner, lzs.data, lzs.size);
        append_huffman_body(&body, inner.data, inner.size, big_endian);
        free(lzs.data);
        buffer_u32(&payload, (uint32_t)inner.size, big_endian);
        buffer_u32(&payload, (uint32_t)body.size, big_endian);
        buffer_append(&payload, body.data, body.size);
        pad4(&payload);
        free(inner.data);
        free(body.data);
        return payload;
    }

    buffer_u32(&payload, (uint32_t)entry->size, big_endian);
    buffer_u32(&payload, (uint32_t)body.size, big_endian);
    buffer_append(&payload, body.data, body.size);
    pad4(&payload);
    free(body.data);
    return payload;
}

static ByteBuffer make_archive(const FixtureEntry *entries, size_t entry_count,
                               bool big_endian) {
    ByteBuffer names = { 0 };
    for (size_t i = 0; i < entry_count; i++) {
        size_t path_size = strlen(entries[i].path);
        assert(path_size > 0 && path_size <= 255);
        uint8_t length = (uint8_t)path_size;
        uint8_t hash = sjis_hash_test((const uint8_t *)entries[i].path, path_size);
        buffer_append(&names, &length, 1);
        buffer_append(&names, &hash, 1);
        buffer_append(&names, entries[i].path, path_size);
        uint8_t zero = 0;
        buffer_append(&names, &zero, 1);
    }

    ByteBuffer string_section = { 0 };
    buffer_u32(&string_section, (uint32_t)names.size, big_endian);
    buffer_u32(&string_section, 0, big_endian);
    buffer_append(&string_section, names.data, names.size);
    pad4(&string_section);

    ByteBuffer *payloads = (ByteBuffer *)calloc(entry_count, sizeof(*payloads));
    assert(payloads != NULL);
    size_t data_start = 8 + entry_count * 8 + string_section.size;
    assert((data_start & 3u) == 0);
    size_t total_size = data_start;
    for (size_t i = 0; i < entry_count; i++) {
        payloads[i] = encoded_payload(&entries[i], big_endian);
        total_size += payloads[i].size;
    }

    ByteBuffer archive = { 0 };
    const uint8_t signature[4] = { 0x78, 0x65, 0x00, 0x01 };
    buffer_append(&archive, signature, sizeof(signature));
    buffer_u32(&archive, (uint32_t)entry_count, big_endian);
    size_t offset = data_start;
    for (size_t i = 0; i < entry_count; i++) {
        buffer_u32(&archive, (uint32_t)entries[i].size, big_endian);
        uint32_t packed = ((uint32_t)entries[i].compression << 28) |
                          (uint32_t)(offset / 4);
        buffer_u32(&archive, packed, big_endian);
        offset += payloads[i].size;
    }
    buffer_append(&archive, string_section.data, string_section.size);
    for (size_t i = 0; i < entry_count; i++) {
        buffer_append(&archive, payloads[i].data, payloads[i].size);
        free(payloads[i].data);
    }
    assert(archive.size == total_size);
    free(payloads);
    free(names.data);
    free(string_section.data);
    return archive;
}

static NkResult open_archive(const ByteBuffer *bytes, NkXbArchive *archive,
                             char *error, size_t error_size) {
    return nk_xb_open_memory(bytes->data, bytes->size, "fixture.xb", false,
                             NULL, archive, error, error_size);
}

static void test_roundtrip_all_compression_modes(void) {
    static const uint8_t raw_data[] = "raw bytes";
    static const uint8_t lzs_data[] = "lzs bytes with a literal run";
    static const uint8_t huffman_data[] = "huffman bytes with a complete table";
    static const uint8_t deflate_data[] = "nested huffman and lzs bytes";
    const FixtureEntry entries[] = {
        { "data/raw.bin", raw_data, sizeof(raw_data) - 1, NK_XB_COMPRESSION_NONE },
        { "data/lzs.bin", lzs_data, sizeof(lzs_data) - 1, NK_XB_COMPRESSION_LZS },
        { "data/huffman.bin", huffman_data, sizeof(huffman_data) - 1, NK_XB_COMPRESSION_HUFFMAN },
        { "data/deflate.bin", deflate_data, sizeof(deflate_data) - 1, NK_XB_COMPRESSION_DEFLATE }
    };
    ByteBuffer bytes = make_archive(entries, 4, false);
    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) == NK_OK);
    assert(archive.entry_count == 4);
    for (size_t i = 0; i < archive.entry_count; i++) {
        uint8_t output[128];
        size_t output_size = 0;
        assert(nk_xb_read_entry(&archive, i, output, sizeof(output), &output_size,
                                error, sizeof(error)) == NK_OK);
        assert(output_size == entries[i].size);
        assert(memcmp(output, entries[i].data, entries[i].size) == 0);
        assert(strcmp(archive.entries[i].path, entries[i].path) == 0);
    }
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] RAW/LZS/HUFFMAN/DEFLATE in-memory roundtrip PASSED\n");
}

static void test_file_backed_archive_is_lazy(void) {
    static const uint8_t raw_data[] = "lazy raw bytes";
    static const uint8_t lzs_data[] = "lazy lzs bytes";
    static const uint8_t huffman_data[] = "lazy huffman bytes";
    const FixtureEntry entries[] = {
        { "data/raw.bin", raw_data, sizeof(raw_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/lzs.bin", lzs_data, sizeof(lzs_data) - 1u, NK_XB_COMPRESSION_LZS },
        { "data/huffman.bin", huffman_data, sizeof(huffman_data) - 1u,
          NK_XB_COMPRESSION_HUFFMAN }
    };
    ByteBuffer bytes = make_archive(entries, sizeof(entries) / sizeof(entries[0]), false);
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy.xb";
    write_file_bytes(path, bytes.data, bytes.size);
    NkXbArchive strict;
    char error[256];
    assert(nk_xb_open_file(path, false, NULL, &strict, error, sizeof(error)) == NK_OK);
    assert(strict.data != NULL);
    nk_xb_close(&strict);
    NkXbArchive archive;
    assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) == NK_OK);
    assert(archive.data == NULL);
    assert(archive.data_size == 0u);
    /* Mounting holds no descriptor; member reads then reuse one cached handle. */
    assert(archive.file_handle == NULL);
    FILE *member_handle = NULL;
    for (size_t pass = 0; pass < 2u; pass++) {
        for (size_t i = 0; i < archive.entry_count; i++) {
            uint8_t output[128];
            size_t output_size = 0;
            assert(nk_xb_read_entry(&archive, i, output, sizeof(output), &output_size,
                                    error, sizeof(error)) == NK_OK);
            assert(output_size == entries[i].size);
            assert(memcmp(output, entries[i].data, entries[i].size) == 0);
            assert(archive.file_handle != NULL);
            if (!member_handle) member_handle = archive.file_handle;
            assert(archive.file_handle == member_handle);
        }
    }
    SrArchiveVfs vfs;
    SrArchiveFile file;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_file(&vfs, path, false, -1, NULL) == NK_OK);
    assert(sr_archive_vfs_lookup(&vfs, "data/raw.bin", -2, &file));
    uint8_t vfs_output[128];
    size_t vfs_output_size = 0;
    assert(sr_archive_vfs_read(&vfs, &file, 2u, vfs_output, 5u,
                               &vfs_output_size) == NK_OK);
    assert(vfs_output_size == 5u && memcmp(vfs_output, raw_data + 2u, 5u) == 0);
    assert(sr_archive_vfs_lookup(&vfs, "data/lzs.bin", -2, &file));
    assert(sr_archive_vfs_read(&vfs, &file, 0u, vfs_output, sizeof(vfs_output),
                               &vfs_output_size) == NK_OK);
    assert(vfs_output_size == sizeof(lzs_data) - 1u &&
           memcmp(vfs_output, lzs_data, vfs_output_size) == 0);
    sr_archive_vfs_destroy(&vfs);
    /* The cached handle must not pin the file on any host: the archive stays deletable
     * while mounted, and the next read fails instead of serving the deleted bytes. */
    assert(archive.file_handle == member_handle);
    assert(remove(path) == 0);
    uint8_t output[128];
    assert(nk_xb_read_entry(&archive, 0u, output, sizeof(output), NULL,
                            error, sizeof(error)) != NK_OK);
    assert(archive.file_handle == NULL);
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] file-backed metadata-only mount and lazy member reads PASSED\n");
}

/* A lazy mount reads the archive's size through its open handle. It still builds the
 * index the whole-file reader builds and still refuses what it refused by path: a
 * missing or empty file, an archive over the byte limit, and truncated metadata. */
static void test_lazy_mount_size_checks(void) {
    static const uint8_t first[] = "first member";
    static const uint8_t second[] = "second member";
    const FixtureEntry entries[] = {
        { "data/first.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/second.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_LZS }
    };
    ByteBuffer bytes = make_archive(entries, sizeof(entries) / sizeof(entries[0]), false);
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy_size.xb";
    write_file_bytes(path, bytes.data, bytes.size);
    char error[256];
    NkXbArchive strict;
    NkXbArchive lazy;
    assert(nk_xb_open_file(path, false, NULL, &strict, error, sizeof(error)) == NK_OK);
    assert(nk_xb_open_file_lazy(path, false, NULL, &lazy, error, sizeof(error)) == NK_OK);
    assert(lazy.source_size == bytes.size && lazy.file_handle == NULL);
    assert(lazy.entry_count == strict.entry_count && lazy.data_start == strict.data_start);
    for (size_t i = 0; i < lazy.entry_count; i++) {
        assert(strcmp(lazy.entries[i].path, strict.entries[i].path) == 0);
        assert(lazy.entries[i].offset == strict.entries[i].offset);
        assert(lazy.entries[i].expanded_size == strict.entries[i].expanded_size);
        assert(lazy.entries[i].span_size == strict.entries[i].span_size);
        assert(lazy.entries[i].compression == strict.entries[i].compression);
    }
    nk_xb_close(&lazy);
    nk_xb_close(&strict);

    NkXbLimits limits = nk_xb_default_limits();
    limits.max_archive_bytes = bytes.size - 1u;
    assert(nk_xb_open_file_lazy(path, false, &limits, &lazy, error, sizeof(error)) != NK_OK);
    assert(strstr(error, "byte limit") != NULL);
    limits.max_archive_bytes = bytes.size;
    assert(nk_xb_open_file_lazy(path, false, &limits, &lazy, error, sizeof(error)) == NK_OK);
    nk_xb_close(&lazy);

    /* Cut inside the string-table header: the metadata runs past the end of the file. */
    write_file_bytes(path, bytes.data, 8u + 2u * 8u + 4u);
    assert(nk_xb_open_file_lazy(path, false, NULL, &lazy, error, sizeof(error)) != NK_OK);
    /* An empty and a missing archive are refused with the strict reader's text. */
    write_file_bytes(path, bytes.data, 0u);
    assert(nk_xb_open_file_lazy(path, false, NULL, &lazy, error, sizeof(error)) != NK_OK);
    assert(strcmp(error, "cannot stat XB archive") == 0);
    assert(nk_xb_open_file(path, false, NULL, &strict, error, sizeof(error)) != NK_OK);
    assert(strcmp(error, "cannot stat XB archive") == 0);
    assert(remove(path) == 0);
    assert(nk_xb_open_file_lazy(path, false, NULL, &lazy, error, sizeof(error)) != NK_OK);
    assert(strcmp(error, "cannot stat XB archive") == 0);
    assert(nk_xb_open_file(path, false, NULL, &strict, error, sizeof(error)) != NK_OK);
    assert(strcmp(error, "cannot stat XB archive") == 0);
    free(bytes.data);
    printf("[XB_TEST] lazy mount size checks through the open handle PASSED\n");
}

static void test_file_backed_duplicate_validation(void) {
    static const uint8_t first[] = "same";
    static const uint8_t second[] = "same";
    static const uint8_t different[] = "different";
    const FixtureEntry identical[] = {
        { "data/shared.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/shared.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer bytes = make_archive(identical, 2u, false);
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy_duplicate.xb";
    write_file_bytes(path, bytes.data, bytes.size);
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) == NK_OK);
    assert(archive.data == NULL && archive.entry_count == 2u);
    nk_xb_close(&archive);
    free(bytes.data);

    FixtureEntry conflict[2];
    memcpy(conflict, identical, sizeof(conflict));
    conflict[1].data = different;
    conflict[1].size = sizeof(different) - 1u;
    bytes = make_archive(conflict, 2u, false);
    write_file_bytes(path, bytes.data, bytes.size);
    assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) != NK_OK);
    remove(path);
    free(bytes.data);
    printf("[XB_TEST] file-backed duplicate-path validation PASSED\n");
}

static void test_lazy_payload_failure_is_deferred(void) {
    static const uint8_t data[] = "lazy payload";
    const FixtureEntry entry = {
        "data/payload.bin", data, sizeof(data) - 1u, NK_XB_COMPRESSION_LZS
    };
    ByteBuffer bytes = make_archive(&entry, 1u, false);
    size_t header_offset = 0u;
    for (size_t i = bytes.size - 8u; i > 8u; i--) {
        if (read_le32_test(bytes.data + i) == entry.size) {
            header_offset = i;
            break;
        }
    }
    assert(header_offset != 0u);
    bytes.data[header_offset] = 0u;
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy_bad_payload.xb";
    write_file_bytes(path, bytes.data, bytes.size);
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) == NK_OK);
    uint8_t output[64];
    assert(nk_xb_read_entry(&archive, 0u, output, sizeof(output), NULL,
                            error, sizeof(error)) != NK_OK);
    nk_xb_close(&archive);
    char strict_error[256];
    assert(nk_xb_open_file(path, false, NULL, &archive, strict_error,
                           sizeof(strict_error)) != NK_OK);
    /* The deferred check is the strict reader's check, with its text. */
    assert(strcmp(error, strict_error) == 0);
    remove(path);
    free(bytes.data);
    printf("[XB_TEST] deferred payload validation fails closed on first read\n");
}

/* A stored entry (compressed size 0) of a compressed kind carries its expanded bytes
 * verbatim, so its payload must hold all of them. A file-backed payload shorter than
 * that is refused on read, for the LZS and Huffman kinds and for the tag-0 nested
 * stream, instead of being copied past the end of the payload. For LZS and Huffman the
 * header check refuses it first, with the text the whole-file reader gives at open. */
static void test_stored_entry_shorter_than_expanded_size(void) {
    static const NkXbCompression kinds[] = {
        NK_XB_COMPRESSION_LZS, NK_XB_COMPRESSION_HUFFMAN, NK_XB_COMPRESSION_DEFLATE
    };
    uint8_t data[64];
    memset(data, 'A', sizeof(data));
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        const FixtureEntry entry = { "data/stored.bin", data, sizeof(data), kinds[k] };
        ByteBuffer bytes = make_archive(&entry, 1u, false);
        /* The first FST record's second word packs the payload offset in words. */
        size_t header_offset = (size_t)(read_le32_test(bytes.data + 12u) & 0x0FFFFFFFu) * 4u;
        assert(header_offset + 12u <= bytes.size);
        /* Mark the entry stored and keep only four body bytes of the 64 it expands to. */
        memset(bytes.data + header_offset + 4u, 0, 4u);
        bytes.size = header_offset + 12u;
        const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_short_stored.xb";
        write_file_bytes(path, bytes.data, bytes.size);
        NkXbArchive archive;
        char error[256];
        assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) == NK_OK);
        uint8_t output[256];
        error[0] = '\0';
        assert(nk_xb_read_entry(&archive, 0u, output, sizeof(output), NULL,
                                error, sizeof(error)) != NK_OK);
        nk_xb_close(&archive);
        if (kinds[k] == NK_XB_COMPRESSION_DEFLATE) {
            assert(strstr(error, "shorter than its expanded size") != NULL);
        } else {
            char strict_error[256];
            assert(strstr(error, "exceeds its FST span") != NULL);
            assert(nk_xb_open_file(path, false, NULL, &archive, strict_error,
                                   sizeof(strict_error)) != NK_OK);
            assert(strcmp(error, strict_error) == 0);
        }
        remove(path);
        free(bytes.data);
    }
    printf("[XB_TEST] a stored entry shorter than its expanded size is refused\n");
}

static void test_huffman_final_buffered_bits(void) {
    uint8_t data[32];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i + 32);
    for (unsigned endian = 0; endian < 2; endian++) {
        for (unsigned nested = 0; nested < 2; nested++) {
            for (size_t size = 1; size <= sizeof(data); size++) {
                FixtureEntry entry = { "data/tail.bin", data, size,
                    nested ? NK_XB_COMPRESSION_DEFLATE : NK_XB_COMPRESSION_HUFFMAN };
                ByteBuffer bytes = make_archive(&entry, 1, endian != 0);
                NkXbArchive archive;
                char error[256];
                assert(nk_xb_open_memory(bytes.data, bytes.size, "tail.xb", endian != 0,
                                         NULL, &archive, error, sizeof(error)) == NK_OK);
                uint8_t output[32];
                size_t output_size = 0;
                NkResult result = nk_xb_read_entry(&archive, 0, output, sizeof(output),
                                                   &output_size, error, sizeof(error));
                if (result != NK_OK) {
                    fprintf(stderr, "tail endian=%u nested=%u size=%zu: %s\n",
                            endian, nested, size, error);
                }
                assert(result == NK_OK);
                assert(output_size == size);
                assert(memcmp(output, data, size) == 0);
                nk_xb_close(&archive);
                free(bytes.data);
            }
        }
    }
    printf("[XB_TEST] Huffman buffered tails and nested LZS, both endians PASSED\n");
}

static void test_big_endian_fields(void) {
    static const uint8_t data[] = "big endian";
    const FixtureEntry entry = { "data/be.bin", data, sizeof(data) - 1, NK_XB_COMPRESSION_LZS };
    ByteBuffer bytes = make_archive(&entry, 1, true);
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_memory(bytes.data, bytes.size, "fixture.xb", true, NULL,
                             &archive, error, sizeof(error)) == NK_OK);
    uint8_t output[32];
    size_t output_size = 0;
    assert(nk_xb_read_entry(&archive, 0, output, sizeof(output), &output_size,
                            error, sizeof(error)) == NK_OK);
    assert(output_size == sizeof(data) - 1);
    assert(memcmp(output, data, output_size) == 0);
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] Big-endian integer fields PASSED\n");
}

static void test_truncated_header(void) {
    const uint8_t truncated[] = { 0x78, 0x65, 0x00, 0x01, 0x01, 0x00, 0x00 };
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_memory(truncated, sizeof(truncated), "truncated.xb", false,
                             NULL, &archive, error, sizeof(error)) != NK_OK);
    printf("[XB_TEST] Truncated archive header rejected: %s\n", error);
}

static void test_path_traversal(void) {
    static const uint8_t data[] = "escape";
    const FixtureEntry entry = { "../../Windows/System32", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_NONE };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) != NK_OK);
    free(bytes.data);
    printf("[XB_TEST] Path traversal rejected: %s\n", error);
}

static void test_corrupt_huffman_prefix(void) {
    static const uint8_t data[] = "huffman";
    const FixtureEntry entry = { "data/corrupt.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_HUFFMAN };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    uint32_t packed = read_le32_test(bytes.data + 12);
    size_t payload_offset = (size_t)(packed & 0x0fffffffu) * 4u;
    assert(payload_offset + 9 < bytes.size);
    /* The first code-length count becomes oversubscribed at length one. */
    bytes.data[payload_offset + 8 + 1] = 255;
    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) == NK_OK);
    uint8_t output[32];
    size_t output_size = 0;
    assert(nk_xb_read_entry(&archive, 0, output, sizeof(output), &output_size,
                            error, sizeof(error)) != NK_OK);
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] Corrupt Huffman prefix rejected: %s\n", error);
}

static void test_truncated_huffman_body(void) {
    static const uint8_t data[] = "huffman";
    const FixtureEntry entry = { "data/truncated.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_HUFFMAN };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    uint32_t packed = read_le32_test(bytes.data + 12);
    size_t payload_offset = (size_t)(packed & 0x0fffffffu) * 4u;
    assert(payload_offset < bytes.size);
    /* Keep the structural header and table, but remove the final encoded word.
     * The decoder must reject the missing word instead of fabricating zeros. */
    assert(bytes.size >= payload_offset + 2 + 2);
    bytes.size -= 2;

    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) == NK_OK);
    uint8_t output[32];
    size_t output_size = 0;
    assert(nk_xb_read_entry(&archive, 0, output, sizeof(output), &output_size,
                            error, sizeof(error)) != NK_OK);
    assert(strstr(error, "truncated Huffman bitstream") != NULL);
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] Truncated Huffman bitstream rejected: %s\n", error);
}

static void test_lzs_lookback_floor(void) {
    static const uint8_t data[] = "bad";
    const FixtureEntry entry = { "data/bad-lzs.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_LZS };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    uint32_t packed = read_le32_test(bytes.data + 12);
    size_t payload_offset = (size_t)(packed & 0x0fffffffu) * 4u;
    /* Replace the legal literal body with a short run at offset 16 while no
     * bytes have been produced. The archive remains structurally parseable;
     * failure must happen in the bounded decoder. */
    assert(payload_offset + 10 < bytes.size);
    bytes.data[payload_offset + 8] = 1;
    bytes.data[payload_offset + 9] = 1;
    bytes.data[payload_offset + 10] = 0;
    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) == NK_OK);
    uint8_t output[32];
    size_t output_size = 0;
    assert(nk_xb_read_entry(&archive, 0, output, sizeof(output), &output_size,
                            error, sizeof(error)) != NK_OK);
    nk_xb_close(&archive);
    free(bytes.data);
    printf("[XB_TEST] LZS lookback below output floor rejected: %s\n", error);
}

static void test_expansion_limit(void) {
    static const uint8_t data[] = "oversized";
    const FixtureEntry entry = { "data/oversized.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_NONE };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    NkXbLimits limits = nk_xb_default_limits();
    limits.max_entry_bytes = 4;
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_memory(bytes.data, bytes.size, "bomb.xb", false, &limits,
                             &archive, error, sizeof(error)) != NK_OK);
    free(bytes.data);
    printf("[XB_TEST] Decompression-bomb entry limit rejected: %s\n", error);
}

static void test_compressed_header_expansion_limit(void) {
    static const uint8_t data[] = "abc";
    const FixtureEntry entry = { "data/compressed-bomb.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_LZS };
    ByteBuffer bytes = make_archive(&entry, 1, false);
    uint32_t packed = read_le32_test(bytes.data + 12);
    size_t payload_offset = (size_t)(packed & 0x0fffffffu) * 4u;
    assert(payload_offset + 8 < bytes.size);
    bytes.data[payload_offset] = 5;
    bytes.data[payload_offset + 1] = 0;
    bytes.data[payload_offset + 2] = 0;
    bytes.data[payload_offset + 3] = 0;
    NkXbLimits limits = nk_xb_default_limits();
    limits.max_entry_bytes = 4;
    NkXbArchive archive;
    char error[256];
    assert(nk_xb_open_memory(bytes.data, bytes.size, "compressed-bomb.xb", false,
                             &limits, &archive, error, sizeof(error)) != NK_OK);
    free(bytes.data);
    printf("[XB_TEST] Compressed-header expansion limit rejected: %s\n", error);
}

static void test_duplicate_canonical_path(void) {
    static const uint8_t first[] = "one";
    static const uint8_t second[] = "two";
    const FixtureEntry entries[] = {
        { "data/item.bin", first, sizeof(first) - 1, NK_XB_COMPRESSION_NONE },
        { "data\\item.bin", second, sizeof(second) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer bytes = make_archive(entries, 2, false);
    NkXbArchive archive;
    char error[256];
    assert(open_archive(&bytes, &archive, error, sizeof(error)) != NK_OK);
    free(bytes.data);
    printf("[XB_TEST] Duplicate canonical path rejected: %s\n", error);
}

/* A compressed entry whose header claims more compressed bytes than its FST span holds.
 * The whole-file reader refuses it at open; a lazy mount, which holds no payload bytes,
 * refuses it on the member's first read with the same text, instead of decoding the
 * whole span as if the header had matched. */
static void test_lazy_read_checks_compressed_header(void) {
    static const NkXbCompression kinds[] = { NK_XB_COMPRESSION_LZS, NK_XB_COMPRESSION_HUFFMAN };
    static const uint8_t data[] = "a compressed member whose header lies about its size";
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        const FixtureEntry entry = { "data/header.bin", data, sizeof(data) - 1u, kinds[k] };
        ByteBuffer bytes = make_archive(&entry, 1u, false);
        size_t header_offset = (size_t)(read_le32_test(bytes.data + 12u) & 0x0FFFFFFFu) * 4u;
        size_t span = bytes.size - header_offset;
        uint32_t claimed = (uint32_t)(span + 64u);
        for (unsigned b = 0; b < 4u; b++) {
            bytes.data[header_offset + 4u + b] = (uint8_t)(claimed >> (8u * b));
        }
        const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy_header.xb";
        write_file_bytes(path, bytes.data, bytes.size);
        NkXbArchive archive;
        char strict_error[256];
        char error[256];
        assert(nk_xb_open_file(path, false, NULL, &archive, strict_error,
                               sizeof(strict_error)) != NK_OK);
        assert(strstr(strict_error, "exceeds its FST span") != NULL);
        assert(nk_xb_open_file_lazy(path, false, NULL, &archive, error, sizeof(error)) == NK_OK);
        uint8_t output[128];
        error[0] = '\0';
        assert(nk_xb_read_entry(&archive, 0u, output, sizeof(output), NULL,
                                error, sizeof(error)) != NK_OK);
        assert(strcmp(error, strict_error) == 0);
        error[0] = '\0';
        assert(nk_xb_read_entry_range(&archive, 0u, 4u, output, 8u, NULL,
                                      error, sizeof(error)) != NK_OK);
        assert(strcmp(error, strict_error) == 0);
        nk_xb_close(&archive);
        remove(path);
        free(bytes.data);
    }
    printf("[XB_TEST] a lazy read refuses a compressed header the strict reader refuses PASSED\n");
}

/* A string table in the retail form, whose compressed size counts its own 8-byte
 * header, directly followed by one 4-byte member: the compressed size runs past the
 * end of the file although its body does not. The lazy mount reads the same bytes the
 * whole-file reader parses (the heap block it would otherwise parse is poisoned first)
 * and builds the same index. */
static void test_lazy_mount_retail_string_table_at_eof(void) {
    static const char member_name[] = "data/a.bin";
    static const uint8_t member[4] = { 'a', 'b', 'c', 'd' };
    ByteBuffer names = { 0 };
    uint8_t length = (uint8_t)(sizeof(member_name) - 1u);
    uint8_t hash = sjis_hash_test((const uint8_t *)member_name, length);
    uint8_t zero = 0u;
    buffer_append(&names, &length, 1u);
    buffer_append(&names, &hash, 1u);
    buffer_append(&names, member_name, length);
    buffer_append(&names, &zero, 1u);
    ByteBuffer lzs = { 0 };
    append_lzs_body(&lzs, names.data, names.size);
    size_t string_offset = 8u + 8u + 8u;
    size_t data_start = (string_offset + lzs.size + 3u) & ~(size_t)3u;
    ByteBuffer bytes = { 0 };
    const uint8_t signature[4] = { 0x78, 0x65, 0x00, 0x01 };
    buffer_append(&bytes, signature, sizeof(signature));
    buffer_u32(&bytes, 1u, false);
    buffer_u32(&bytes, (uint32_t)sizeof(member), false);
    buffer_u32(&bytes, ((uint32_t)NK_XB_COMPRESSION_NONE << 28) | (uint32_t)(data_start / 4u),
               false);
    buffer_u32(&bytes, (uint32_t)names.size, false);
    buffer_u32(&bytes, (uint32_t)(lzs.size + 8u), false);
    buffer_append(&bytes, lzs.data, lzs.size);
    pad4(&bytes);
    assert(bytes.size == data_start);
    buffer_append(&bytes, member, sizeof(member));
    /* The compressed size reaches past the end of the file. */
    assert(string_offset + lzs.size + 8u > bytes.size);
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_lazy_retail_strings.xb";
    write_file_bytes(path, bytes.data, bytes.size);
    char error[256];
    for (int round = 0; round < 4; round++) {
        uint8_t *poison = (uint8_t *)malloc(bytes.size);
        assert(poison != NULL);
        memset(poison, 0xA5, bytes.size);
        free(poison);
        NkXbArchive lazy;
        NkResult lazy_result = nk_xb_open_file_lazy(path, false, NULL, &lazy, error,
                                                    sizeof(error));
        if (lazy_result != NK_OK) fprintf(stderr, "lazy retail strings: %s\n", error);
        assert(lazy_result == NK_OK);
        assert(lazy.entry_count == 1u && strcmp(lazy.entries[0].path, member_name) == 0);
        assert(lazy.data_start == data_start);
        uint8_t output[8];
        size_t output_size = 0;
        assert(nk_xb_read_entry(&lazy, 0u, output, sizeof(output), &output_size,
                                error, sizeof(error)) == NK_OK);
        assert(output_size == sizeof(member) && memcmp(output, member, sizeof(member)) == 0);
        nk_xb_close(&lazy);
    }
    NkXbArchive strict;
    assert(nk_xb_open_file(path, false, NULL, &strict, error, sizeof(error)) == NK_OK);
    assert(strict.entry_count == 1u && strcmp(strict.entries[0].path, member_name) == 0);
    assert(strict.data_start == data_start);
    nk_xb_close(&strict);
    remove(path);
    free(bytes.data);
    free(lzs.data);
    free(names.data);
    printf("[XB_TEST] lazy mount reads a retail string table that ends at EOF PASSED\n");
}

/* Writes a fixture archive and unpacks it into a fresh folder under the build root. */
static NkResult unpack_fixture(const FixtureEntry *entries, size_t count, char *dest,
                               size_t dest_size, char *error, size_t error_size) {
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack.xb";
    snprintf(dest, dest_size, "%s", SR_SELFTEST_BUILD_ROOT "/test_xb_unpack.d");
    if (nk_platform_dir_exists(dest)) assert(native_test_remove_tree(dest));
    ByteBuffer bytes = make_archive(entries, count, false);
    write_file_bytes(path, bytes.data, bytes.size);
    free(bytes.data);
    error[0] = '\0';
    NkResult result = nk_xb_unpack(path, dest, NULL, NULL, error, error_size);
    remove(path);
    return result;
}

/* A member whose name Windows would map onto a device or onto another name (a
 * reserved stem, with or without an extension, or a component ending in a dot or a
 * space) is refused by name before anything is written, on every host, as a ZIP entry
 * is. Names that only resemble one still unpack. */
static void test_unpack_refuses_host_aliased_names(void) {
    static const uint8_t data[] = "member";
    static const char *const refused[] = {
        "NUL", "data/con.txt", "data/COM1", "lpt9.bin", "CON .png", "aux.tar.gz",
        "a.", "dir./x", "foo ", "dir /x"
    };
    char dest[512];
    char error[256];
    char probe[600];
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        const FixtureEntry entries[] = {
            { "data/ok.bin", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
            { refused[i], data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE }
        };
        NkResult result = unpack_fixture(entries, 2u, dest, sizeof(dest), error, sizeof(error));
        if (result == NK_OK) fprintf(stderr, "unpacked a host-aliased name: '%s'\n", refused[i]);
        assert(result != NK_OK);
        assert(strstr(error, "XB member") != NULL);
        snprintf(probe, sizeof(probe), "%s/data/ok.bin", dest);
        assert(!nk_platform_file_exists(probe));
    }
    const FixtureEntry allowed[] = {
        { "data/CONSOLE.bin", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/NULL.txt", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/a.b", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/.hidden", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/COM10", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(allowed, sizeof(allowed) / sizeof(allowed[0]), dest, sizeof(dest),
                          error, sizeof(error)) == NK_OK);
    snprintf(probe, sizeof(probe), "%s/data/CONSOLE.bin", dest);
    assert(nk_platform_file_exists(probe));
    assert(native_test_remove_tree(dest));
    printf("[XB_TEST] unpack refuses device names and trailing dots or spaces PASSED\n");
}

/* Two members whose names differ only in letter case land on one file on Windows, so
 * when their contents differ the second would silently replace the first: unpack
 * refuses them on every host (identical contents: test_unpack_keeps_identical_case_pairs). The
 * case of an ASCII letter and of a two-byte Shift-JIS full-width Latin, Greek or
 * Cyrillic letter counts (Windows converts CP932 to UTF-16 and NTFS folds those). A
 * katakana trail byte in the ASCII letter range is not a letter, two different
 * full-width letters stay distinct, and an exact duplicate with the same bytes (which
 * the parser accepts) still unpacks. */
static void test_unpack_refuses_case_collisions(void) {
    static const uint8_t first[] = "first";
    static const uint8_t second[] = "second";
    char dest[512];
    char error[256];
    char probe[600];
    const FixtureEntry folded[] = {
        { "DATA/A.BIN", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/a.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(folded, 2u, dest, sizeof(dest), error, sizeof(error)) != NK_OK);
    assert(strstr(error, "letter case") != NULL);
    snprintf(probe, sizeof(probe), "%s/DATA/A.BIN", dest);
    assert(!nk_platform_file_exists(probe));
    const FixtureEntry folder_case[] = {
        { "Data/one.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "dATA/ONE.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(folder_case, 2u, dest, sizeof(dest), error, sizeof(error)) != NK_OK);
    assert(strstr(error, "letter case") != NULL);

    /* Full-width Latin A (0x82 0x60, U+FF21) and a (0x82 0x81, U+FF41), Greek Alpha
     * (0x83 0x9F) and alpha (0x83 0xBF), Cyrillic Io (0x84 0x46) and io (0x84 0x76),
     * and Cyrillic Ya (0x84 0x60) and ya (0x84 0x91), in a file or a folder name. */
    static const char *const wide_pairs[][2] = {
        { "\x82\x60.BIN", "\x82\x81.BIN" },
        { "\x83\x9F/x.bin", "\x83\xBF/x.bin" },
        { "k\x84\x46.bin", "k\x84\x76.bin" },
        { "\x84\x60" "z.bin", "\x84\x91" "z.bin" }
    };
    for (size_t p = 0; p < sizeof(wide_pairs) / sizeof(wide_pairs[0]); p++) {
        const FixtureEntry wide[] = {
            { wide_pairs[p][0], first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
            { wide_pairs[p][1], second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
        };
        assert(unpack_fixture(wide, 2u, dest, sizeof(dest), error, sizeof(error)) != NK_OK);
        assert(strstr(error, "letter case") != NULL);
    }
    /* Full-width A (0x82 0x60) and b (0x82 0x82), Cyrillic Ya (0x84 0x60) and yu
     * (0x84 0x90): different letters, not two cases of one. */
    const FixtureEntry wide_distinct[] = {
        { "\x82\x60.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "\x82\x82.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE },
        { "\x84\x60.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "\x84\x90.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(wide_distinct, 4u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);

    /* 0x83 0x41 and 0x83 0x61 are two different katakana. */
    const FixtureEntry sjis[] = {
        { "\x83\x41.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "\x83\x61.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(sjis, 2u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);
    const FixtureEntry same[] = {
        { "data/same.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/same.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(same, 2u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);
    snprintf(probe, sizeof(probe), "%s/data/same.bin", dest);
    assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(first) - 1u));
    assert(native_test_remove_tree(dest));
    printf("[XB_TEST] unpack refuses names that differ only in letter case PASSED\n");
}

/* Reads a whole file into `out`; returns its size, or -1. */
static long read_small_file(const char *path, uint8_t *out, size_t capacity) {
    FILE *file = fopen(path, "rb");
    if (!file) return -1;
    size_t got = fread(out, 1, capacity, file);
    int extra = fgetc(file);
    fclose(file);
    return extra == EOF ? (long)got : -1;
}

/* After an unpack that kept a case pair: on a host whose names fold, the pair is one file
   reached by either spelling; elsewhere each name is its own file. Either way each name
   holds `content`. */
static void assert_unpacked_member(const char *dest, const char *member,
                                   const uint8_t *content, size_t size) {
    char probe[600];
    uint8_t read_back[256];
    snprintf(probe, sizeof(probe), "%s/%s", dest, member);
    long got = read_small_file(probe, read_back, sizeof(read_back));
    if (got != (long)size) fprintf(stderr, "[XB_TEST] %s holds %ld bytes\n", member, got);
    assert(got == (long)size);
    assert(memcmp(read_back, content, size) == 0);
}

/* The guest's open of `key` through the archive VFS (keys fold ASCII case on every host)
   reads `content`. */
static void assert_archive_vfs_reads(const SrArchiveVfs *vfs, const char *key,
                                     const uint8_t *content, size_t size) {
    SrArchiveFile file;
    uint8_t read_back[256];
    size_t read_size = 0;
    assert(sr_archive_vfs_lookup(vfs, key, -2, &file));
    assert(file.size == size);
    assert(sr_archive_vfs_read((SrArchiveVfs *)vfs, &file, 0u, read_back, sizeof(read_back),
                               &read_size) == NK_OK);
    assert(read_size == size && memcmp(read_back, content, size) == 0);
}

/* #3262: Hot Shots Tennis has members whose names differ only in letter case and whose
 * contents are identical (c02_gi_Shadow.gim and c02_gi_shadow.gim). Writing either gives
 * the same file, so unpack keeps such a pair on every host, compared on the decoded bytes
 * (one copy may be compressed, the other stored), and the guest reads the same bytes
 * under either spelling. A pair, or a third name of a group, whose contents differ, even
 * at the same size, is still refused, naming both members, before anything is written. */
static void test_unpack_keeps_identical_case_pairs(void) {
    static const uint8_t shadow[] = "shadow texture, the same bytes under both names";
    static const uint8_t other[] = "shadow texture, other bytes under the second name";
    static const uint8_t six_a[] = "first!";
    static const uint8_t six_b[] = "second";
    char dest[512];
    char error[256];
    char probe[600];

    const FixtureEntry pair[] = {
        { "data/court/c02_gi_Shadow.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/other.bin", six_a, sizeof(six_a) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/court/c02_gi_shadow.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_LZS }
    };
    NkResult result = unpack_fixture(pair, 3u, dest, sizeof(dest), error, sizeof(error));
    if (result != NK_OK) fprintf(stderr, "[XB_TEST] identical case pair refused: %s\n", error);
    assert(result == NK_OK);
    assert_unpacked_member(dest, "data/court/c02_gi_Shadow.gim", shadow, sizeof(shadow) - 1u);
    assert_unpacked_member(dest, "data/court/c02_gi_shadow.gim", shadow, sizeof(shadow) - 1u);
    assert_unpacked_member(dest, "data/other.bin", six_a, sizeof(six_a) - 1u);
    assert(native_test_remove_tree(dest));
    {
        ByteBuffer archive = make_archive(pair, 3u, false);
        SrArchiveVfs vfs;
        sr_archive_vfs_init(&vfs);
        assert(sr_archive_vfs_mount_memory(&vfs, archive.data, archive.size, "court.xb",
                                           false, -1, NULL) == NK_OK);
        assert_archive_vfs_reads(&vfs, "data/court/c02_gi_Shadow.gim", shadow,
                                 sizeof(shadow) - 1u);
        assert_archive_vfs_reads(&vfs, "data/court/c02_gi_shadow.gim", shadow,
                                 sizeof(shadow) - 1u);
        assert_archive_vfs_reads(&vfs, "DATA/COURT/C02_GI_SHADOW.GIM", shadow,
                                 sizeof(shadow) - 1u);
        sr_archive_vfs_destroy(&vfs);
        free(archive.data);
    }

    /* Different contents: refused by name, nothing written. */
    const FixtureEntry differ[] = {
        { "data/court/c02_gi_Shadow.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/court/c02_gi_shadow.gim", other, sizeof(other) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(differ, 2u, dest, sizeof(dest), error, sizeof(error)) ==
           NK_ERROR_INVALID_XB);
    assert(strstr(error, "letter case") != NULL);
    assert(strstr(error, "contents differ") != NULL);
    assert(strstr(error, "'data/court/c02_gi_Shadow.gim'") != NULL);
    assert(strstr(error, "'data/court/c02_gi_shadow.gim'") != NULL);
    snprintf(probe, sizeof(probe), "%s/data/court/c02_gi_Shadow.gim", dest);
    assert(!nk_platform_file_exists(probe));

    /* The same size, different bytes. */
    const FixtureEntry same_size[] = {
        { "x/A.bin", six_a, sizeof(six_a) - 1u, NK_XB_COMPRESSION_NONE },
        { "x/a.bin", six_b, sizeof(six_b) - 1u, NK_XB_COMPRESSION_LZS }
    };
    assert(sizeof(six_a) == sizeof(six_b));
    assert(unpack_fixture(same_size, 2u, dest, sizeof(dest), error, sizeof(error)) ==
           NK_ERROR_INVALID_XB);
    assert(strstr(error, "contents differ") != NULL);

    /* Full-width Latin A (0x82 0x60) and a (0x82 0x81): the same content is kept, and the
       message shows a Shift-JIS name as '?' when the contents differ. */
    const FixtureEntry wide_same[] = {
        { "w/\x82\x60.bin", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "w/\x82\x81.bin", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(wide_same, 2u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);
    assert(native_test_remove_tree(dest));
    const FixtureEntry wide_differ[] = {
        { "w/\x82\x60.bin", six_a, sizeof(six_a) - 1u, NK_XB_COMPRESSION_NONE },
        { "w/\x82\x81.bin", six_b, sizeof(six_b) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(wide_differ, 2u, dest, sizeof(dest), error, sizeof(error)) ==
           NK_ERROR_INVALID_XB);
    assert(strstr(error, "letter case") != NULL);
    assert(strstr(error, "'w/??.bin'") != NULL);

    /* Three names of one group: all the same is kept; a third that differs from the
       first is refused, naming the group's first member and itself. */
    const FixtureEntry three_same[] = {
        { "t/LOGO.GIM", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "t/logo.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_LZS },
        { "t/Logo.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(three_same, 3u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);
    assert_unpacked_member(dest, "t/Logo.gim", shadow, sizeof(shadow) - 1u);
    assert(native_test_remove_tree(dest));
    const FixtureEntry three_differ[] = {
        { "t/LOGO.GIM", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "t/logo.gim", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "t/Logo.gim", other, sizeof(other) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(three_differ, 3u, dest, sizeof(dest), error, sizeof(error)) ==
           NK_ERROR_INVALID_XB);
    assert(strstr(error, "'t/LOGO.GIM' and 't/Logo.gim'") != NULL);
    snprintf(probe, sizeof(probe), "%s/t/LOGO.GIM", dest);
    assert(!nk_platform_file_exists(probe));

    /* Two CP932 spellings of one character (0xED 0x40 and 0xFA 0x5C, both U+7E8A) are one
       file on a host whose names fold: with the same content they unpack there too, and
       on every other host as two files. */
    const FixtureEntry spellings[] = {
        { "\xED\x40.bin", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE },
        { "\xFA\x5C.bin", shadow, sizeof(shadow) - 1u, NK_XB_COMPRESSION_NONE }
    };
    result = unpack_fixture(spellings, 2u, dest, sizeof(dest), error, sizeof(error));
    if (result != NK_OK) fprintf(stderr, "[XB_TEST] identical spellings refused: %s\n", error);
    assert(result == NK_OK);
    assert(native_test_remove_tree(dest));
    printf("[XB_TEST] unpack keeps case pairs with identical contents PASSED\n");
}

/* A case pair whose second member cannot be decoded is not "the same content": the
 * comparison's read error stops the unpack with the decoder's own message, before the
 * first member of the archive is written (#3265 review). The LZS body of p/pair.bin
 * starts with a back-reference while nothing has been produced, as in
 * test_lzs_lookback_floor; the archive still opens, so only the comparison reads it. */
static void test_unpack_case_pair_read_error_writes_nothing(void) {
    static uint8_t pair_bytes[4096];
    static const uint8_t first_bytes[] = "first member";
    char dest[512];
    char error[256];
    char probe[600];
    for (size_t i = 0; i < sizeof(pair_bytes); i++) pair_bytes[i] = (uint8_t)(i * 7u + 3u);
    const FixtureEntry entries[] = {
        { "aaa/first.bin", first_bytes, sizeof(first_bytes) - 1u, NK_XB_COMPRESSION_NONE },
        { "p/Pair.bin", pair_bytes, sizeof(pair_bytes), NK_XB_COMPRESSION_NONE },
        { "p/pair.bin", pair_bytes, sizeof(pair_bytes), NK_XB_COMPRESSION_LZS }
    };
    ByteBuffer bytes = make_archive(entries, 3u, false);
    /* The third FST record's second word packs that member's payload offset in words. */
    size_t payload = (size_t)(read_le32_test(bytes.data + 8u + 2u * 8u + 4u) & 0x0FFFFFFFu) * 4u;
    assert(payload + 10u < bytes.size);
    bytes.data[payload + 8u] = 1u;
    bytes.data[payload + 9u] = 1u;
    bytes.data[payload + 10u] = 0u;
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_xb_pair_read_error.xb";
    snprintf(dest, sizeof(dest), "%s", SR_SELFTEST_BUILD_ROOT "/test_xb_pair_read_error.d");
    if (nk_platform_dir_exists(dest)) assert(native_test_remove_tree(dest));
    write_file_bytes(path, bytes.data, bytes.size);
    free(bytes.data);
    error[0] = '\0';
    NkResult result = nk_xb_unpack(path, dest, NULL, NULL, error, sizeof(error));
    remove(path);
    if (result == NK_OK) fprintf(stderr, "[XB_TEST] undecodable case pair unpacked\n");
    assert(result != NK_OK);
    assert(error[0] != '\0');
    assert(strstr(error, "contents differ") == NULL);
    snprintf(probe, sizeof(probe), "%s/aaa/first.bin", dest);
    assert(!nk_platform_file_exists(probe));
    if (nk_platform_dir_exists(dest)) assert(native_test_remove_tree(dest));
    printf("[XB_TEST] unpack stops on a case pair it cannot read, writing nothing: %s\n", error);
}

/* The refusal names both members in full at their longest (63 characters each) within
 * a 256-byte buffer, the size staging gives it (#3265 review): for a letter-case pair on
 * every host, and on a host whose names fold for two Shift-JIS spellings of one
 * character, whose message is the longer one. */
static void test_unpack_case_pair_message_names_both(void) {
    static const uint8_t one[] = "one";
    static const uint8_t two[] = "two";
    char dest[512];
    char error[256];
    char first[64];
    char second[64];
    char quoted[160];
    /* 63 characters: a 55-character folder, '/', and a 7-character file name. */
    memset(first, 'd', 55u);
    first[55] = '/';
    memcpy(first + 56, "Abc.bin", 8u);
    memcpy(second, first, sizeof(first));
    second[56] = 'a';
    assert(strlen(first) == 63u && strlen(second) == 63u);
    const FixtureEntry ascii[] = {
        { first, one, sizeof(one) - 1u, NK_XB_COMPRESSION_NONE },
        { second, two, sizeof(two) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(ascii, 2u, dest, sizeof(dest), error, sizeof(error)) ==
           NK_ERROR_INVALID_XB);
    snprintf(quoted, sizeof(quoted), "'%s'", first);
    assert(strstr(error, quoted) != NULL);
    snprintf(quoted, sizeof(quoted), "'%s'", second);
    assert(strstr(error, quoted) != NULL);
    assert(strstr(error, "contents differ") != NULL);

    /* 0xED 0x40 and 0xFA 0x5C (both U+7E8A): a 56-character folder, '/', two bytes and
       ".bin" make 63 bytes, shown as 63 characters. */
    memset(first, 'k', 56u);
    first[56] = '/';
    memcpy(first + 57, "\xED\x40.bin", 7u);
    memcpy(second, first, sizeof(first));
    second[57] = '\xFA';
    second[58] = '\x5C';
    assert(strlen(first) == 63u && strlen(second) == 63u);
    const FixtureEntry spellings[] = {
        { first, one, sizeof(one) - 1u, NK_XB_COMPRESSION_NONE },
        { second, two, sizeof(two) - 1u, NK_XB_COMPRESSION_NONE }
    };
    NkResult result = unpack_fixture(spellings, 2u, dest, sizeof(dest), error, sizeof(error));
    if (nk_platform_paths_fold_case()) {
        /* The lead bytes show as '?'; the trail bytes 0x40 and 0x5C are printable. */
        assert(result == NK_ERROR_INVALID_XB);
        assert(strstr(error, "one file on this host") != NULL);
        first[57] = '?';
        second[57] = '?';
        snprintf(quoted, sizeof(quoted), "'%s'", first);
        assert(strstr(error, quoted) != NULL);
        snprintf(quoted, sizeof(quoted), "'%s'", second);
        assert(strstr(error, quoted) != NULL);
        assert(strstr(error, "contents differ") != NULL);
    } else {
        assert(result == NK_OK);
    }
    if (nk_platform_dir_exists(dest)) assert(native_test_remove_tree(dest));
    printf("[XB_TEST] a case-pair refusal names both members in full PASSED\n");
}

/* Windows writes a member as its CP932 name converted to UTF-16, and some different
 * Shift-JIS bytes land on one file there: 0xED 0x40 (NEC-selected IBM extension) and
 * 0xFA 0x5C (IBM extension) both decode to U+7E8A, and 0xFA 0x40 (small Roman numeral
 * one, U+2170) folds onto 0x87 0x54 (capital Roman numeral one, U+2160). On a host
 * whose file names fold case, unpack refuses each pair by name before writing either;
 * on a POSIX host the names stay distinct Shift-JIS bytes and both members unpack. */
static void test_unpack_refuses_windows_name_aliases(void) {
    static const uint8_t first[] = "first";
    static const uint8_t second[] = "second";
    static const char *const pairs[][2] = {
        { "\xED\x40.bin", "\xFA\x5C.bin" },
        { "\xFA\x40.bin", "\x87\x54.bin" },
        { "dir/\x87\x90.bin", "dir/\x81\xE0.bin" }
    };
    char dest[512];
    char error[256];
    char probe[600];
    bool folds = nk_platform_paths_fold_case();
    for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
        const FixtureEntry entries[] = {
            { pairs[p][0], first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
            { pairs[p][1], second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
        };
        NkResult result = unpack_fixture(entries, 2u, dest, sizeof(dest), error, sizeof(error));
        snprintf(probe, sizeof(probe), "%s/%s", dest, pairs[p][1]);
        if (folds) {
            if (result == NK_OK) fprintf(stderr, "unpacked a Windows name alias, pair %zu\n", p);
            assert(result != NK_OK);
            assert(strstr(error, "one file on this host") != NULL);
        } else {
            assert(result == NK_OK);
            assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(second) - 1u));
        }
    }
    /* Two distinct kanji still unpack side by side on every host. */
    const FixtureEntry distinct[] = {
        { "\x88\x9F.bin", first, sizeof(first) - 1u, NK_XB_COMPRESSION_NONE },
        { "\x88\xA0.bin", second, sizeof(second) - 1u, NK_XB_COMPRESSION_NONE }
    };
    assert(unpack_fixture(distinct, 2u, dest, sizeof(dest), error, sizeof(error)) == NK_OK);
    assert(native_test_remove_tree(dest));
    printf("[XB_TEST] unpack refuses Shift-JIS names Windows writes as one file PASSED\n");
}

/* The Shift-JIS character 0x83 0x5C carries a 0x5C trail byte, a backslash in ASCII.
 * Unpack writes the member into the destination itself: on POSIX, where the name stays
 * Shift-JIS bytes, no folder named after its lead byte appears beside it. */
static void test_unpack_sjis_trail_backslash_is_not_a_separator(void) {
    static const uint8_t data[] = "katakana";
    char dest[512];
    char error[256];
    const FixtureEntry entries[] = {
        { "\x83\x5c.bin", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE },
        { "dir/\x95\x5c.dat", data, sizeof(data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    NkResult result = unpack_fixture(entries, 2u, dest, sizeof(dest), error, sizeof(error));
    if (result != NK_OK) fprintf(stderr, "unpack SJIS 0x5C trail: %s\n", error);
    assert(result == NK_OK);
#if defined(__APPLE__)
    char probe[600];
    snprintf(probe, sizeof(probe), "%s/\xE3\x82\xBD.bin", dest);
    assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(data) - 1u));
    snprintf(probe, sizeof(probe), "%s/dir/\xE8\xA1\xA8.dat", dest);
    assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(data) - 1u));
#elif !defined(_WIN32) && !defined(_WIN64)
    char probe[600];
    snprintf(probe, sizeof(probe), "%s/\x83", dest);
    assert(!nk_platform_dir_exists(probe));
    snprintf(probe, sizeof(probe), "%s/dir/\x95", dest);
    assert(!nk_platform_dir_exists(probe));
    snprintf(probe, sizeof(probe), "%s/\x83\x5c.bin", dest);
    assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(data) - 1u));
    snprintf(probe, sizeof(probe), "%s/dir/\x95\x5c.dat", dest);
    assert(nk_platform_get_file_size(probe) == (int64_t)(sizeof(data) - 1u));
#endif
    assert(native_test_remove_tree(dest));
    printf("[XB_TEST] a Shift-JIS 0x5C trail byte is not a path separator PASSED\n");
}

static uint32_t fuzz_next(uint32_t *state) {
    uint32_t value = *state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static void test_deterministic_mutation_fuzz(void) {
    static const uint8_t data[] = "mutation corpus";
    const FixtureEntry entry = { "data/fuzz.bin", data, sizeof(data) - 1,
                                 NK_XB_COMPRESSION_DEFLATE };
    ByteBuffer seed = make_archive(&entry, 1, false);
    uint8_t *mutated = (uint8_t *)malloc(seed.size);
    assert(mutated != NULL);
    uint32_t state = 0x9e3779b9u;
    char error[256];
    for (unsigned iteration = 0; iteration < 2048; iteration++) {
        memcpy(mutated, seed.data, seed.size);
        size_t mutations = (size_t)(fuzz_next(&state) % 4u) + 1u;
        for (size_t mutation = 0; mutation < mutations; mutation++) {
            size_t index = (size_t)(fuzz_next(&state) % seed.size);
            mutated[index] ^= (uint8_t)fuzz_next(&state);
        }
        NkXbArchive archive;
        if (nk_xb_open_memory(mutated, seed.size, "mutated.xb", false, NULL,
                              &archive, error, sizeof(error)) == NK_OK) {
            for (size_t i = 0; i < archive.entry_count; i++) {
                /* The decoder gets the first 128 bytes; the guard bytes after them must
                 * stay untouched, so an overrun that does not crash still fails here. */
                enum { OUTPUT_CAPACITY = 128, GUARD_BYTES = 64 };
                uint8_t output[OUTPUT_CAPACITY + GUARD_BYTES];
                memset(output, 0xA5, sizeof(output));
                size_t output_size = 0;
                error[0] = '\0';
                NkResult read = nk_xb_read_entry(&archive, i, output, OUTPUT_CAPACITY,
                                                 &output_size, error, sizeof(error));
                for (size_t g = OUTPUT_CAPACITY; g < sizeof(output); g++) {
                    assert(output[g] == 0xA5);
                }
                if (read == NK_OK) {
                    assert(output_size <= OUTPUT_CAPACITY);
                    assert((uint64_t)output_size == archive.entries[i].expanded_size);
                } else {
                    /* A refused member is named, never a silent failure. */
                    assert(error[0] != '\0');
                }
            }
            nk_xb_close(&archive);
        }
    }
    free(mutated);
    free(seed.data);
    printf("[XB_TEST] Deterministic 2048-mutation hostile corpus completed PASSED\n");
}


static void test_archive_vfs_keeps_one_open_handle(void) {
    static const uint8_t first_data[] = "first archive";
    static const uint8_t second_data[] = "second archive";
    const FixtureEntry first_entries[] = {
        { "data/first.bin", first_data, sizeof(first_data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    const FixtureEntry second_entries[] = {
        { "data/second.bin", second_data, sizeof(second_data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer first = make_archive(first_entries, 1u, false);
    ByteBuffer second = make_archive(second_entries, 1u, false);
    const char *first_path = SR_SELFTEST_BUILD_ROOT "/test_xb_handle_a.xb";
    const char *second_path = SR_SELFTEST_BUILD_ROOT "/test_xb_handle_b.xb";
    write_file_bytes(first_path, first.data, first.size);
    write_file_bytes(second_path, second.data, second.size);

    SrArchiveVfs vfs;
    SrArchiveFile file;
    uint8_t output[32];
    size_t output_size = 0;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_file(&vfs, first_path, false, -1, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_file(&vfs, second_path, false, -1, NULL) == NK_OK);
    assert(vfs.mounts[0].file_handle == NULL && vfs.mounts[1].file_handle == NULL);
    assert(sr_archive_vfs_lookup(&vfs, "data/first.bin", -2, &file));
    assert(sr_archive_vfs_read(&vfs, &file, 0u, output, 4u, &output_size) == NK_OK);
    assert(output_size == 4u && memcmp(output, first_data, 4u) == 0);
    FILE *first_handle = vfs.mounts[0].file_handle;
    assert(first_handle != NULL);
    /* Chunked reads of one member, as the HLE file reads issue them, reuse the handle. */
    assert(sr_archive_vfs_read(&vfs, &file, 4u, output, 4u, &output_size) == NK_OK);
    assert(output_size == 4u && memcmp(output, first_data + 4u, 4u) == 0);
    assert(vfs.mounts[0].file_handle == first_handle);
    /* Reading another mount releases the first one's handle. */
    assert(sr_archive_vfs_lookup(&vfs, "data/second.bin", -2, &file));
    assert(sr_archive_vfs_read(&vfs, &file, 0u, output, sizeof(output),
                               &output_size) == NK_OK);
    assert(output_size == sizeof(second_data) - 1u &&
           memcmp(output, second_data, output_size) == 0);
    assert(vfs.mounts[0].file_handle == NULL && vfs.mounts[1].file_handle != NULL);
    sr_archive_vfs_destroy(&vfs);
    assert(remove(first_path) == 0 && remove(second_path) == 0);
    free(first.data);
    free(second.data);
    printf("[XB_TEST] archive VFS keeps one cached member-read handle PASSED\n");
}

static void test_staging_cleanup_boundary(void) {
    const char *root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_cleanup";
    const char *nested = SR_SELFTEST_BUILD_ROOT "/.staging_xb_cleanup/nested";
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/.staging_xb_cleanup/nested/member.bin";
    /* The refusal of a name without the ".staging_" prefix is probed on a disposable
     * folder, never on the build root itself: if the guard regressed, the recursive
     * discard would delete only this probe, and the kept sentinel shows the refusal. */
    const char *probe = SR_SELFTEST_BUILD_ROOT "/xb_discard_probe";
    const char *probe_file = SR_SELFTEST_BUILD_ROOT "/xb_discard_probe/sentinel.bin";
    static const uint8_t sentinel[] = "keep";
    assert(nk_platform_mkdir_p(probe));
    write_file_bytes(probe_file, sentinel, sizeof(sentinel) - 1);
    assert(!player_stage_discard(probe));
    assert(nk_platform_file_exists(probe_file));
    assert(remove(probe_file) == 0);
    test_rmdir(probe);
    (void)player_stage_discard(root);
    assert(nk_platform_mkdir_p(nested));
    static const uint8_t data[] = "cleanup";
    write_file_bytes(file_path, data, sizeof(data) - 1);
    assert(nk_platform_dir_exists(root));
    assert(player_stage_discard(root));
    assert(!nk_platform_dir_exists(root));
    printf("[XB_TEST] Staging cleanup boundary and safe basename check PASSED\n");
}

/* Another program (an antivirus scanner, an indexer) may hold a just-extracted
 * file open with delete sharing. Discarding the tree still removes it: the file
 * leaves the folder at once, so its parent folders can go too. */
static void test_staging_discard_with_a_shared_open_file(void) {
    const char *root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_shared_handle";
    const char *nested = SR_SELFTEST_BUILD_ROOT "/.staging_xb_shared_handle/nested";
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/.staging_xb_shared_handle/nested/held.bin";
    (void)player_stage_discard(root);
    assert(nk_platform_mkdir_p(nested));
    static const uint8_t data[] = "held by another program";
    write_file_bytes(file_path, data, sizeof(data) - 1);
#if defined(_WIN32) || defined(_WIN64)
    HANDLE holder = CreateFileA(file_path, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(holder != INVALID_HANDLE_VALUE);
#else
    int holder = open(file_path, O_RDONLY);
    assert(holder >= 0);
#endif
    bool discarded = player_stage_discard(root);
    bool root_left = nk_platform_dir_exists(root);
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(holder);
#else
    close(holder);
#endif
    if (!discarded || root_left) {
        fprintf(stderr, "[XB_TEST] discard with a shared open file: discarded=%d left=%d\n",
                (int)discarded, (int)root_left);
        (void)player_stage_discard(root);
    }
    assert(discarded);
    assert(!root_left);
    printf("[XB_TEST] Staging discard with another program's open file PASSED\n");
}

/* The user, a backup tool or a sync client may mark a file or folder in a
 * staging tree read-only. Discarding the tree still removes it, as
 * nk_platform_remove_tree does; otherwise every later staging of the title
 * stops on a cleanup that closing programs cannot fix (audit 2026-11-17). */
static void test_staging_discard_with_read_only_entries(void) {
    const char *root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_read_only";
    const char *nested = SR_SELFTEST_BUILD_ROOT "/.staging_xb_read_only/nested";
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/.staging_xb_read_only/nested/locked.bin";
    (void)player_stage_discard(root);
    assert(nk_platform_mkdir_p(nested));
    static const uint8_t data[] = "read-only member";
    write_file_bytes(file_path, data, sizeof(data) - 1);
#if defined(_WIN32) || defined(_WIN64)
    assert(SetFileAttributesA(file_path, FILE_ATTRIBUTE_READONLY));
    assert(SetFileAttributesA(nested, FILE_ATTRIBUTE_READONLY));
#else
    assert(chmod(file_path, 0444) == 0);
#endif
    bool discarded = player_stage_discard(root);
    bool root_left = nk_platform_dir_exists(root);
    if (!discarded || root_left) {
        fprintf(stderr, "[XB_TEST] discard with read-only entries: discarded=%d left=%d\n",
                (int)discarded, (int)root_left);
#if defined(_WIN32) || defined(_WIN64)
        (void)SetFileAttributesA(file_path, FILE_ATTRIBUTE_NORMAL);
        (void)SetFileAttributesA(nested, FILE_ATTRIBUTE_NORMAL);
#endif
        (void)player_stage_discard(root);
    }
    assert(discarded);
    assert(!root_left);
    printf("[XB_TEST] Staging discard with read-only entries PASSED\n");
}

static void test_staging_discard_reparse_boundary(void) {
#if defined(_WIN32) || defined(_WIN64)
    const char *root = SR_SELFTEST_BUILD_ROOT "/.staging_reparse_boundary";
    const char *outside = SR_SELFTEST_BUILD_ROOT "/staging_discard_outside";
    const char *outside_file = SR_SELFTEST_BUILD_ROOT "/staging_discard_outside/sentinel.bin";
    (void)player_stage_discard(root);
    remove(outside_file);
    test_rmdir(outside);
    assert(nk_platform_mkdir_p(root));
    assert(nk_platform_mkdir_p(outside));
    static const uint8_t data[] = "outside";
    write_file_bytes(outside_file, data, sizeof(data) - 1);

    /* The relative target resolves outside the staging root. On hosts without
     * symlink creation rights, retain the rest of the native suite but make
     * the missing adversarial capability explicit. */
    /* The narrow API: the scratch root is a narrow macro, and these names are ASCII. */
    if (!CreateSymbolicLinkA(SR_SELFTEST_BUILD_ROOT "/.staging_reparse_boundary/escaped",
                             "..\\staging_discard_outside",
                             SYMBOLIC_LINK_FLAG_DIRECTORY |
                             SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        DWORD error = GetLastError();
        remove(outside_file);
        test_rmdir(outside);
        (void)player_stage_discard(root);
        if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD) {
            printf("[XB_TEST] Windows reparse-point discard regression SKIP (symlink creation unavailable)\n");
            g_skipped_cases++;
            return;
        }
        assert(!"CreateSymbolicLinkW failed unexpectedly");
    }

    assert(player_stage_discard(root));
    assert(GetFileAttributesA(SR_SELFTEST_BUILD_ROOT "/staging_discard_outside/sentinel.bin") !=
           INVALID_FILE_ATTRIBUTES);
    assert(GetFileAttributesA(SR_SELFTEST_BUILD_ROOT "/.staging_reparse_boundary") ==
           INVALID_FILE_ATTRIBUTES);
    remove(outside_file);
    test_rmdir(outside);
    printf("[XB_TEST] Windows reparse-point discard boundary PASSED\n");
#else
    const char *root = SR_SELFTEST_BUILD_ROOT "/.staging_symlink_boundary";
    const char *outside = SR_SELFTEST_BUILD_ROOT "/staging_discard_posix_outside";
    const char *outside_file = SR_SELFTEST_BUILD_ROOT "/staging_discard_posix_outside/sentinel.bin";
    const char *escaped = SR_SELFTEST_BUILD_ROOT "/.staging_symlink_boundary/escaped";
    (void)player_stage_discard(root);
    remove(outside_file);
    test_rmdir(outside);
    assert(nk_platform_mkdir_p(root));
    assert(nk_platform_mkdir_p(outside));
    static const uint8_t data[] = "outside";
    write_file_bytes(outside_file, data, sizeof(data) - 1);

    if (symlink("../staging_discard_posix_outside", escaped) != 0) {
        int error = errno;
        (void)player_stage_discard(root);
        remove(outside_file);
        test_rmdir(outside);
        if (error == EACCES || error == EPERM || error == ENOSYS) {
            printf("[XB_TEST] POSIX symlink discard regression SKIP (symlink creation unavailable)\n");
            g_skipped_cases++;
            return;
        }
        assert(!"symlink failed unexpectedly");
    }

    assert(player_stage_discard(root));
    assert(nk_platform_get_file_size(outside_file) == (int64_t)(sizeof(data) - 1));
    assert(!nk_platform_dir_exists(root));
    remove(outside_file);
    test_rmdir(outside);
    printf("[XB_TEST] POSIX symlink discard boundary PASSED\n");
#endif
}

typedef struct {
    const char *name;
    uint32_t lba;
    uint32_t size;
    uint8_t flags;
} IsoFixtureChild;

static size_t iso_record(uint8_t *record, uint32_t lba, uint32_t size,
                         uint8_t flags, const uint8_t *name, size_t name_size) {
    size_t record_size = 33 + name_size + ((name_size & 1u) == 0 ? 1u : 0u);
    memset(record, 0, record_size);
    record[0] = (uint8_t)record_size;
    record[2] = (uint8_t)lba;
    record[3] = (uint8_t)(lba >> 8);
    record[4] = (uint8_t)(lba >> 16);
    record[5] = (uint8_t)(lba >> 24);
    record[6] = (uint8_t)(lba >> 24);
    record[7] = (uint8_t)(lba >> 16);
    record[8] = (uint8_t)(lba >> 8);
    record[9] = (uint8_t)lba;
    record[10] = (uint8_t)size;
    record[11] = (uint8_t)(size >> 8);
    record[12] = (uint8_t)(size >> 16);
    record[13] = (uint8_t)(size >> 24);
    record[14] = (uint8_t)(size >> 24);
    record[15] = (uint8_t)(size >> 16);
    record[16] = (uint8_t)(size >> 8);
    record[17] = (uint8_t)size;
    record[25] = flags;
    record[32] = (uint8_t)name_size;
    memcpy(record + 33, name, name_size);
    return record_size;
}

static void iso_directory(uint8_t *sector, uint32_t self_lba, uint32_t parent_lba,
                          const IsoFixtureChild *children, size_t child_count) {
    size_t offset = 0;
    const uint8_t dot = 0;
    const uint8_t dotdot = 1;
    offset += iso_record(sector + offset, self_lba, 2048, 2, &dot, 1);
    offset += iso_record(sector + offset, parent_lba, 2048, 2, &dotdot, 1);
    for (size_t i = 0; i < child_count; i++) {
        size_t name_size = strlen(children[i].name);
        offset += iso_record(sector + offset, children[i].lba, children[i].size,
                             children[i].flags, (const uint8_t *)children[i].name,
                             name_size);
    }
    assert(offset < 2048);
}

static void write_file_bytes(const char *path, const void *data, size_t size) {
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(data, 1, size, file) == size);
    assert(fclose(file) == 0);
}

static void staging_progress(const char *current_path, int percent,
                             size_t files_extracted, size_t total_files,
                             void *userdata) {
    (void)current_path;
    (void)percent;
    (void)userdata;
    assert(files_extracted <= total_files || total_files == 0);
}

static void test_iso_to_native_staging_pipeline(void) {
    static const uint8_t raw_data[] = "staged native XB data";
    static const uint8_t audio_data[] = "synthetic sound";
    static const uint8_t visual_data[] = "synthetic texture";
    static const uint8_t layout_data[] = "synthetic menu layout";
    const FixtureEntry xb_entries[] = {
        { "data/raw.bin", raw_data, sizeof(raw_data) - 1, NK_XB_COMPRESSION_NONE },
        { "data/sound/theme.sgd", audio_data, sizeof(audio_data) - 1, NK_XB_COMPRESSION_NONE },
        { "data/menu/title.gim", visual_data, sizeof(visual_data) - 1, NK_XB_COMPRESSION_NONE },
        { "data/menu/layout.bin", layout_data, sizeof(layout_data) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer xb = make_archive(xb_entries, sizeof(xb_entries) / sizeof(xb_entries[0]), false);
    assert(xb.size < 2048);

    const char *iso_path = SR_SELFTEST_BUILD_ROOT "/test_xb_staging.iso";
    const char *stage_root = SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output";
    const char *appdata_root = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata";
    const char *userprofile_root = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user";
    const char *libfont_source = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM/DUMP/libfont.prx";
    const char *psmf_source = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM/DUMP/PRX/scePsmf_library.prx";
    const char *psmfp_source = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP/PSP/SYSTEM/DUMP/scePsmfP_library.prx";
    const char *libfont_destination = SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED/decrypted/libfont.prx";
    const char *psmf_destination = SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED/decrypted/scePsmf_library.prx";
    const char *psmfp_destination = SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED/decrypted/scePsmfP_library.prx";
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT));
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM/DUMP/PRX"));
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP/PSP/SYSTEM/DUMP"));
    static const uint8_t libfont_data[] = "synthetic libfont";
    static const uint8_t psmf_data[] = "synthetic psmf";
    static const uint8_t psmfp_data[] = "synthetic psmfp";
    write_file_bytes(libfont_source, libfont_data, sizeof(libfont_data) - 1);
    write_file_bytes(psmf_source, psmf_data, sizeof(psmf_data) - 1);
    write_file_bytes(psmfp_source, psmfp_data, sizeof(psmfp_data) - 1);
    char old_appdata[4096];
    char old_userprofile[4096];
    bool had_appdata;
    bool had_userprofile;
    capture_environment_value("APPDATA", old_appdata, sizeof(old_appdata), &had_appdata);
    capture_environment_value("USERPROFILE", old_userprofile, sizeof(old_userprofile), &had_userprofile);
    set_environment_value("APPDATA", appdata_root);
    set_environment_value("USERPROFILE", userprofile_root);
#if !defined(_WIN32) && !defined(_WIN64)
    /* POSIX PRX discovery checks the XDG folders and HOME layouts before APPDATA and
     * USERPROFILE. Point them at an empty folder so only the synthetic trees above can
     * supply the modules, never a PPSSPP profile on the developer's machine. */
    const char *empty_home = SR_SELFTEST_BUILD_ROOT "/test_ppsspp_empty_home";
    assert(nk_platform_mkdir_p(empty_home));
    static const char *const posix_profile_variables[] = {
        "HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"
    };
    enum { POSIX_PROFILE_VARIABLES = 3 };
    char old_profile[POSIX_PROFILE_VARIABLES][4096];
    bool had_profile[POSIX_PROFILE_VARIABLES];
    for (size_t i = 0; i < POSIX_PROFILE_VARIABLES; i++) {
        capture_environment_value(posix_profile_variables[i], old_profile[i],
                                  sizeof(old_profile[i]), &had_profile[i]);
        set_environment_value(posix_profile_variables[i], empty_home);
    }
#endif
    remove(iso_path);
    char eboot_path[256];
    char archive_path[256];
    char raw_path[256];
    char audio_path[256];
    char visual_path[256];
    char layout_path[256];
    snprintf(eboot_path, sizeof(eboot_path), "%s/EBOOT.BIN", stage_root);
    snprintf(archive_path, sizeof(archive_path), "%s/xbdata/assets.xb", stage_root);
    snprintf(raw_path, sizeof(raw_path), "%s/xbdata/assets.xb.d/data/raw.bin", stage_root);
    snprintf(audio_path, sizeof(audio_path), "%s/xbdata/assets.xb.d/data/sound/theme.sgd", stage_root);
    snprintf(visual_path, sizeof(visual_path), "%s/xbdata/assets.xb.d/data/menu/title.gim", stage_root);
    snprintf(layout_path, sizeof(layout_path), "%s/xbdata/assets.xb.d/data/menu/layout.bin", stage_root);
    remove(raw_path);
    remove(audio_path);
    remove(visual_path);
    remove(layout_path);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data/sound");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data/menu");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d");
    remove(archive_path);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata");
    remove(eboot_path);
    remove(libfont_destination);
    remove(psmf_destination);
    remove(psmfp_destination);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED/decrypted");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED");
    test_rmdir(stage_root);

    const size_t sector_count = 32;
    const size_t image_size = sector_count * 2048;
    uint8_t *image = (uint8_t *)calloc(1, image_size);
    assert(image != NULL);
    uint8_t *pvd = image + 16 * 2048;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    const uint8_t root_name = 0;
    iso_record(pvd + 156, 17, 2048, 2, &root_name, 1);

    const IsoFixtureChild root_children[] = {
        { "PSP_GAME", 18, 2048, 2 }
    };
    const IsoFixtureChild psp_children[] = {
        { "SYSDIR", 19, 2048, 2 },
        { "USRDIR", 20, 2048, 2 }
    };
    const IsoFixtureChild sys_children[] = {
        { "EBOOT.BIN", 21, 4, 0 }
    };
    const IsoFixtureChild usr_children[] = {
        { "xbdata", 22, 2048, 2 }
    };
    const IsoFixtureChild xb_children[] = {
        { "assets.xb", 23, (uint32_t)xb.size, 0 }
    };
    iso_directory(image + 17 * 2048, 17, 17, root_children, 1);
    iso_directory(image + 18 * 2048, 18, 17, psp_children, 2);
    iso_directory(image + 19 * 2048, 19, 18, sys_children, 1);
    iso_directory(image + 20 * 2048, 20, 18, usr_children, 1);
    iso_directory(image + 22 * 2048, 22, 20, xb_children, 1);
    memcpy(image + 21 * 2048, "BOOT", 4);
    memcpy(image + 23 * 2048, xb.data, xb.size);

    PlayerStageCallbacks callbacks = { NULL, staging_progress, NULL };
    PlayerStageSummary summary;
    char error[256];
    static const char *const loose_content_roots[] = { "xbdata" };

    /* ISO directory identifiers carry an explicit byte length. A raw NUL in
     * that span must not be accepted and then truncated into a colliding C
     * string by the staging walker. The first root child starts after the two
     * 34-byte structural records. */
    uint8_t *root_child = image + 17 * 2048 + 68;
    assert(root_child[0] == 42 && root_child[32] == 8);
    root_child[32] = 9; /* PSP_GAME plus the following raw NUL byte */
    const char *nul_stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_nul_identifier";
    (void)player_stage_discard(nul_stage_root);
    write_file_bytes(iso_path, image, image_size);
    assert(player_stage_game_with_summary(iso_path, nul_stage_root,
                                          loose_content_roots,
                                          sizeof(loose_content_roots) /
                                              sizeof(loose_content_roots[0]),
                                          &callbacks, &summary, error,
                                          sizeof(error)) == NK_ERROR_INVALID_ISO);
    assert(player_stage_discard(nul_stage_root));
    remove(iso_path);
    root_child[32] = 8;
    write_file_bytes(iso_path, image, image_size);
    free(image);
    free(xb.data);

    NkResult stage_result = player_stage_game_with_summary(
        iso_path, stage_root, loose_content_roots,
        sizeof(loose_content_roots) / sizeof(loose_content_roots[0]),
        &callbacks, &summary, error, sizeof(error));
    if (stage_result != NK_OK) {
        fprintf(stderr, "[XB_TEST] valid staging unexpectedly failed (%d): %s\n",
                (int)stage_result, error);
    }
    assert(stage_result == NK_OK);
    assert(summary.extracted_asset_count == 4);
    assert(summary.extracted_audio_count == 1);
    assert(summary.extracted_visual_count == 1);
    assert(summary.extracted_layout_count == 2);

    /* A staging request without loose-content bindings stages only EBOOT.BIN;
     * the player does not infer another payload directory from the ISO. */
    const char *empty_iso_path = SR_SELFTEST_BUILD_ROOT "/test_xb_empty_stage.iso";
    const char *empty_stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_empty_assets";
    const size_t empty_image_size = 32u * 2048u;
    uint8_t *empty_image = (uint8_t *)calloc(1, empty_image_size);
    assert(empty_image != NULL);
    uint8_t *empty_pvd = empty_image + 16u * 2048u;
    empty_pvd[0] = 1;
    memcpy(empty_pvd + 1, "CD001", 5);
    empty_pvd[6] = 1;
    iso_record(empty_pvd + 156, 17, 2048, 2, &root_name, 1);
    const IsoFixtureChild empty_root_children[] = {
        { "PSP_GAME", 18, 2048, 2 }
    };
    const IsoFixtureChild empty_game_children[] = {
        { "SYSDIR", 19, 2048, 2 }
    };
    const IsoFixtureChild empty_sysdir_children[] = {
        { "EBOOT.BIN", 21, 4, 0 }
    };
    iso_directory(empty_image + 17u * 2048u, 17, 17,
                  empty_root_children, 1);
    iso_directory(empty_image + 18u * 2048u, 18, 17,
                  empty_game_children, 1);
    iso_directory(empty_image + 19u * 2048u, 19, 18,
                  empty_sysdir_children, 1);
    memcpy(empty_image + 21u * 2048u, "BOOT", 4);
    (void)player_stage_discard(empty_stage_root);
    write_file_bytes(empty_iso_path, empty_image, empty_image_size);
    free(empty_image);
    assert(player_stage_game_with_summary(empty_iso_path, empty_stage_root,
                                          NULL, 0, &callbacks, &summary, error,
                                          sizeof(error)) == NK_OK);
    assert(error[0] == '\0');
    assert(summary.extracted_asset_count == 0);
    char empty_eboot_path[256];
    snprintf(empty_eboot_path, sizeof(empty_eboot_path), "%s/EBOOT.BIN",
             empty_stage_root);
    assert(nk_platform_file_exists(empty_eboot_path));
    assert(player_stage_discard(empty_stage_root));
    remove(empty_iso_path);

    /* Direct ISO-stage failures carry an actionable code/message into the
     * wizard card instead of the previous generic "game staging failed". */
    const char *missing_stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_missing_input";
    (void)player_stage_discard(missing_stage_root);
    assert(player_stage_game_with_summary(SR_SELFTEST_BUILD_ROOT "/no_such_source_owned_iso.iso",
                                          missing_stage_root, NULL, 0, &callbacks,
                                          &summary, error, sizeof(error)) ==
           NK_ERROR_FILE_NOT_FOUND);
    assert(strstr(error, "[STAGE_REQUIRED_FILE_MISSING]") != NULL);
    assert(!nk_platform_dir_exists(missing_stage_root));
    assert(player_stage_game_with_summary(NULL, missing_stage_root, NULL, 0,
                                          &callbacks, &summary, error,
                                          sizeof(error)) ==
           NK_ERROR_GENERIC);
    assert(strstr(error, "[STAGE_REQUEST_INVALID]") != NULL);
    const char *bad_iso_path = SR_SELFTEST_BUILD_ROOT "/test_xb_malformed_stage.iso";
    const char *bad_stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_malformed_input";
    (void)player_stage_discard(bad_stage_root);
    write_file_bytes(bad_iso_path, "not an ISO", 10);
    assert(player_stage_game_with_summary(bad_iso_path, bad_stage_root,
                                          NULL, 0, &callbacks, &summary, error,
                                          sizeof(error)) == NK_ERROR_INVALID_ISO);
    assert(strstr(error, "[STAGE_ISO_INVALID]") != NULL);
    assert(!nk_platform_dir_exists(bad_stage_root));
    remove(bad_iso_path);

    FILE *prx_file = fopen(libfont_destination, "rb");
    assert(prx_file != NULL);
    char prx_buffer[64] = { 0 };
    assert(fread(prx_buffer, 1, sizeof(libfont_data) - 1, prx_file) == sizeof(libfont_data) - 1);
    assert(fclose(prx_file) == 0);
    assert(memcmp(prx_buffer, libfont_data, sizeof(libfont_data) - 1) == 0);
    prx_file = fopen(psmf_destination, "rb");
    assert(prx_file != NULL);
    memset(prx_buffer, 0, sizeof(prx_buffer));
    assert(fread(prx_buffer, 1, sizeof(psmf_data) - 1, prx_file) == sizeof(psmf_data) - 1);
    assert(fclose(prx_file) == 0);
    assert(memcmp(prx_buffer, psmf_data, sizeof(psmf_data) - 1) == 0);
    prx_file = fopen(psmfp_destination, "rb");
    assert(prx_file != NULL);
    memset(prx_buffer, 0, sizeof(prx_buffer));
    assert(fread(prx_buffer, 1, sizeof(psmfp_data) - 1, prx_file) == sizeof(psmfp_data) - 1);
    assert(fclose(prx_file) == 0);
    assert(memcmp(prx_buffer, psmfp_data, sizeof(psmfp_data) - 1) == 0);

    FILE *file = fopen(eboot_path, "rb");
    assert(file != NULL);
    char eboot[8] = { 0 };
    assert(fread(eboot, 1, 4, file) == 4);
    assert(fclose(file) == 0);
    assert(memcmp(eboot, "BOOT", 4) == 0);
    file = fopen(raw_path, "rb");
    assert(file != NULL);
    char staged[64] = { 0 };
    assert(fread(staged, 1, sizeof(raw_data) - 1, file) == sizeof(raw_data) - 1);
    assert(fclose(file) == 0);
    assert(memcmp(staged, raw_data, sizeof(raw_data) - 1) == 0);

    remove(raw_path);
    remove(audio_path);
    remove(visual_path);
    remove(layout_path);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data/sound");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data/menu");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d/data");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata/assets.xb.d");
    remove(archive_path);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/xbdata");
    remove(eboot_path);
    remove(iso_path);
    remove(libfont_destination);
    remove(psmf_destination);
    remove(psmfp_destination);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED/decrypted");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_xb_staging_output/EXTRACTED");
    test_rmdir(stage_root);
    remove(libfont_source);
    remove(psmf_source);
    remove(psmfp_source);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM/DUMP/PRX");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM/DUMP");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP/SYSTEM");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP/PSP");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_appdata/PPSSPP");
    test_rmdir(appdata_root);
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP/PSP/SYSTEM/DUMP");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP/PSP/SYSTEM");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP/PSP");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents/PPSSPP");
    test_rmdir(SR_SELFTEST_BUILD_ROOT "/test_ppsspp_user/Documents");
    test_rmdir(userprofile_root);
    restore_environment_value("APPDATA", old_appdata, had_appdata);
    restore_environment_value("USERPROFILE", old_userprofile, had_userprofile);
#if !defined(_WIN32) && !defined(_WIN64)
    for (size_t i = 0; i < POSIX_PROFILE_VARIABLES; i++) {
        restore_environment_value(posix_profile_variables[i], old_profile[i], had_profile[i]);
    }
    test_rmdir(empty_home);
#endif
    printf("[XB_TEST] ISO EBOOT + xbdata native staging pipeline PASSED\n");
}

/* Staging unpacks every archive the runtime asset index reads back: ".xb" and
   ".xb<N>" for any decimal N (sr_asset_index_key_from_rel), not only .xb0-.xb3.
   A name that only starts like one (".xbx") is a plain file. */
static void test_staging_unpacks_every_xb_variant(void) {
    static const uint8_t member[] = "variant member";
    const FixtureEntry entries[] = {
        { "data/member.bin", member, sizeof(member) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer xb = make_archive(entries, 1, false);
    assert(xb.size < 2048);
    const char *iso_path = SR_SELFTEST_BUILD_ROOT "/test_xb_variants.iso";
    const char *stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_variants";
    /* No PPSSPP dump folder answers for this run's support-module lookup. */
    const char *no_ppsspp = SR_SELFTEST_BUILD_ROOT "/test_xb_variants_no_ppsspp";
    char old_appdata[4096];
    char old_userprofile[4096];
    bool had_appdata;
    bool had_userprofile;
    capture_environment_value("APPDATA", old_appdata, sizeof(old_appdata), &had_appdata);
    capture_environment_value("USERPROFILE", old_userprofile, sizeof(old_userprofile),
                              &had_userprofile);
    set_environment_value("APPDATA", no_ppsspp);
    set_environment_value("USERPROFILE", no_ppsspp);

    const size_t image_size = 32u * 2048u;
    uint8_t *image = (uint8_t *)calloc(1, image_size);
    assert(image != NULL);
    uint8_t *pvd = image + 16 * 2048;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    const uint8_t root_name = 0;
    iso_record(pvd + 156, 17, 2048, 2, &root_name, 1);
    const IsoFixtureChild root_children[] = { { "PSP_GAME", 18, 2048, 2 } };
    const IsoFixtureChild psp_children[] = {
        { "SYSDIR", 19, 2048, 2 },
        { "USRDIR", 20, 2048, 2 }
    };
    const IsoFixtureChild sys_children[] = { { "EBOOT.BIN", 21, 4, 0 } };
    const IsoFixtureChild usr_children[] = { { "xbdata", 22, 2048, 2 } };
    const IsoFixtureChild xb_children[] = {
        { "a.xb4", 23, (uint32_t)xb.size, 0 },
        { "b.XB12", 24, (uint32_t)xb.size, 0 },
        { "c.xbx", 25, (uint32_t)xb.size, 0 }
    };
    iso_directory(image + 17 * 2048, 17, 17, root_children, 1);
    iso_directory(image + 18 * 2048, 18, 17, psp_children, 2);
    iso_directory(image + 19 * 2048, 19, 18, sys_children, 1);
    iso_directory(image + 20 * 2048, 20, 18, usr_children, 1);
    iso_directory(image + 22 * 2048, 22, 20, xb_children, 3);
    memcpy(image + 21 * 2048, "BOOT", 4);
    for (uint32_t lba = 23; lba <= 25; lba++) memcpy(image + lba * 2048u, xb.data, xb.size);
    write_file_bytes(iso_path, image, image_size);
    free(image);
    free(xb.data);

    PlayerStageCallbacks callbacks = { NULL, staging_progress, NULL };
    PlayerStageSummary summary;
    char error[256];
    static const char *const loose_content_roots[] = { "xbdata" };
    (void)player_stage_discard(stage_root);
    NkResult result = player_stage_game_with_summary(iso_path, stage_root,
                                                     loose_content_roots, 1, &callbacks,
                                                     &summary, error, sizeof(error));
    if (result != NK_OK) {
        fprintf(stderr, "[XB_TEST] variant staging failed (%d): %s\n", (int)result, error);
    }
    assert(result == NK_OK);
    assert(summary.extracted_asset_count == 2);
    char path[512];
    snprintf(path, sizeof(path), "%s/xbdata/a.xb4.d/data/member.bin", stage_root);
    assert(nk_platform_file_exists(path));
    snprintf(path, sizeof(path), "%s/xbdata/b.XB12.d/data/member.bin", stage_root);
    assert(nk_platform_file_exists(path));
    snprintf(path, sizeof(path), "%s/xbdata/c.xbx", stage_root);
    assert(nk_platform_file_exists(path));
    snprintf(path, sizeof(path), "%s/xbdata/c.xbx.d", stage_root);
    assert(!nk_platform_dir_exists(path));
    assert(player_stage_discard(stage_root));
    remove(iso_path);
    restore_environment_value("APPDATA", old_appdata, had_appdata);
    restore_environment_value("USERPROFILE", old_userprofile, had_userprofile);
    printf("[XB_TEST] every .xb<N> archive variant is unpacked PASSED\n");
}

/* #3422: a disc folder FOO.XB.d beside the archive FOO.XB. The player unpacks the archive into
 * FOO.XB.d, the same host folder the disc's own directory stages into, so one member M.BIN would
 * silently replace the other. Staging is refused, in either record order, and the staging root
 * is discarded. */
static void test_staging_refuses_xb_folder_collision(void) {
    static const uint8_t archive_member[] = "AAAA";
    const FixtureEntry entries[] = {
        { "M.BIN", archive_member, sizeof(archive_member) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer xb = make_archive(entries, 1, false);
    assert(xb.size < 2048);
    const char *iso_path = SR_SELFTEST_BUILD_ROOT "/test_xb_folder_collision.iso";
    const char *stage_root = SR_SELFTEST_BUILD_ROOT "/.staging_xb_folder_collision";
    const char *no_ppsspp = SR_SELFTEST_BUILD_ROOT "/test_xb_folder_collision_no_ppsspp";
    char old_appdata[4096];
    char old_userprofile[4096];
    bool had_appdata;
    bool had_userprofile;
    capture_environment_value("APPDATA", old_appdata, sizeof(old_appdata), &had_appdata);
    capture_environment_value("USERPROFILE", old_userprofile, sizeof(old_userprofile),
                              &had_userprofile);
    set_environment_value("APPDATA", no_ppsspp);
    set_environment_value("USERPROFILE", no_ppsspp);

    for (int archive_first = 1; archive_first >= 0; archive_first--) {
        const size_t image_size = 32u * 2048u;
        uint8_t *image = (uint8_t *)calloc(1, image_size);
        assert(image != NULL);
        uint8_t *pvd = image + 16 * 2048;
        pvd[0] = 1;
        memcpy(pvd + 1, "CD001", 5);
        pvd[6] = 1;
        const uint8_t root_name = 0;
        iso_record(pvd + 156, 17, 2048, 2, &root_name, 1);
        const IsoFixtureChild root_children[] = { { "PSP_GAME", 18, 2048, 2 } };
        const IsoFixtureChild psp_children[] = {
            { "SYSDIR", 19, 2048, 2 },
            { "USRDIR", 20, 2048, 2 }
        };
        const IsoFixtureChild sys_children[] = { { "EBOOT.BIN", 21, 4, 0 } };
        const IsoFixtureChild usr_children[] = { { "xbdata", 22, 2048, 2 } };
        const IsoFixtureChild archive = { "FOO.XB;1", 23, (uint32_t)xb.size, 0 };
        const IsoFixtureChild folder = { "FOO.XB.d", 24, 2048, 2 };
        const IsoFixtureChild xb_children[] = {
            archive_first ? archive : folder, archive_first ? folder : archive
        };
        const IsoFixtureChild folder_children[] = { { "M.BIN;1", 25, 4, 0 } };
        iso_directory(image + 17 * 2048, 17, 17, root_children, 1);
        iso_directory(image + 18 * 2048, 18, 17, psp_children, 2);
        iso_directory(image + 19 * 2048, 19, 18, sys_children, 1);
        iso_directory(image + 20 * 2048, 20, 18, usr_children, 1);
        iso_directory(image + 22 * 2048, 22, 20, xb_children, 2);
        iso_directory(image + 24 * 2048, 24, 22, folder_children, 1);
        memcpy(image + 21 * 2048, "BOOT", 4);
        memcpy(image + 23 * 2048, xb.data, xb.size);
        memcpy(image + 25 * 2048, "BBBB", 4);
        write_file_bytes(iso_path, image, image_size);
        free(image);

        PlayerStageCallbacks callbacks = { NULL, staging_progress, NULL };
        PlayerStageSummary summary;
        char error[256];
        static const char *const loose_content_roots[] = { "xbdata" };
        (void)player_stage_discard(stage_root);
        NkResult result = player_stage_game_with_summary(iso_path, stage_root,
                                                         loose_content_roots, 1, &callbacks,
                                                         &summary, error, sizeof(error));
        if (result != NK_ERROR_INVALID_ISO) {
            fprintf(stderr, "[XB_TEST] FOO.XB beside FOO.XB.d (archive %s) gave %d\n",
                    archive_first ? "first" : "second", (int)result);
        }
        assert(result == NK_ERROR_INVALID_ISO);
        assert(!nk_platform_dir_exists(stage_root));
        remove(iso_path);
    }
    free(xb.data);
    restore_environment_value("APPDATA", old_appdata, had_appdata);
    restore_environment_value("USERPROFILE", old_userprofile, had_userprofile);
    printf("[XB_TEST] an archive beside a disc folder of its unpack name is refused PASSED\n");
}

static int archive_list_has(const SrVfsDirList *list, const char *name) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].name, name) == 0) return 1;
    }
    return 0;
}

static void test_archive_vfs_mount_scaling(void) {
    static const size_t archive_counts[] = { 250u, 500u, 1000u, 2000u };
    const size_t members_per_archive = 8u;
    uint8_t payload[8] = { 0 };
    FixtureEntry entries[8];
    char paths[8][64];

    for (size_t scale = 0; scale < sizeof(archive_counts) / sizeof(archive_counts[0]); scale++) {
        size_t archive_count = archive_counts[scale];
        ByteBuffer *archives = (ByteBuffer *)calloc(archive_count, sizeof(*archives));
        assert(archives != NULL);
        for (size_t archive_index = 0; archive_index < archive_count; archive_index++) {
            for (size_t member_index = 0; member_index < members_per_archive; member_index++) {
                snprintf(paths[member_index], sizeof(paths[member_index]),
                         "data/gen/a%04zu/f%02zu.bin", archive_index, member_index);
                entries[member_index].path = paths[member_index];
                entries[member_index].data = payload + member_index;
                entries[member_index].size = 1u;
                entries[member_index].compression = NK_XB_COMPRESSION_NONE;
            }
            archives[archive_index] = make_archive(entries, members_per_archive, false);
        }

        SrArchiveVfs vfs;
        sr_archive_vfs_init(&vfs);
        clock_t started = clock();
        for (size_t archive_index = 0; archive_index < archive_count; archive_index++) {
            assert(sr_archive_vfs_mount_memory(&vfs, archives[archive_index].data,
                                               archives[archive_index].size, "scale.xb", false,
                                               -1, NULL) == NK_OK);
        }
        clock_t finished = clock();
        assert(sr_archive_vfs_mount_count(&vfs) == archive_count);
        assert(sr_archive_vfs_entry_count(&vfs) == archive_count * members_per_archive);
        assert(sr_archive_vfs_index_sort_count(&vfs) == 0u);
        clock_t finalize_started = clock();
        assert(sr_archive_vfs_finalize(&vfs));
        clock_t finalize_finished = clock();
        assert(sr_archive_vfs_index_sort_count(&vfs) == 1u);
        for (size_t archive_index = 0; archive_index < archive_count; archive_index++) {
            for (size_t member_index = 0; member_index < members_per_archive; member_index++) {
                char query[64];
                SrArchiveFile file;
                snprintf(query, sizeof(query), "data/gen/a%04zu/f%02zu.bin",
                         archive_index, member_index);
                assert(sr_archive_vfs_lookup(&vfs, query, -2, &file));
                assert(file.mount_index == archive_index);
                assert(file.entry_index == member_index);
                assert(file.size == 1u);
            }
        }
        assert(sr_archive_vfs_index_sort_count(&vfs) == 1u);
        printf("[ARCHIVE_VFS] mount scaling N=%zu M=%zu mount=%.6f finalize=%.6f total=%.6f CPU seconds sorts=%zu\n",
               archive_count, members_per_archive,
               (double)(finished - started) / CLOCKS_PER_SEC,
               (double)(finalize_finished - finalize_started) / CLOCKS_PER_SEC,
               (double)(finalize_finished - started) / CLOCKS_PER_SEC,
               sr_archive_vfs_index_sort_count(&vfs));
        sr_archive_vfs_destroy(&vfs);
        for (size_t archive_index = 0; archive_index < archive_count; archive_index++) {
            free(archives[archive_index].data);
        }
        free(archives);
    }
}

static const SrVfsDirEntry *archive_list_find(const SrVfsDirList *list, const char *name) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].name, name) == 0) return &list->entries[i];
    }
    return NULL;
}

/* The XB reader keeps a Shift-JIS pair byte for byte, so a trail byte 0x5c (the second
 * byte of characters such as 0x95 0x5c and 0x8f 0x5c) is part of the name, not a
 * separator. Such members mount, open by the guest's key (which keeps a pair byte for
 * byte and folds the ASCII letters around it: sr_vfs_fold_guest_key), and are listed as
 * files, not as directories. A '/' after a lead byte is a separator, so the spelling an
 * older guest key folded a trail 0x5c into names another path. */
static void test_archive_vfs_sjis_trail_5c_member(void) {
    static const uint8_t first_data[] = "first";
    static const uint8_t end_data[] = "trail at the end";
    static const uint8_t middle_data[] = "trail in the middle";
    static const uint8_t nested_data[] = "below a trail directory";
    static const uint8_t upper_data[] = "upper trail";
    static const uint8_t bar_data[] = "trail 0x7c";
    const FixtureEntry entries[6] = {
        { "data/first.bin", first_data, sizeof(first_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/\x95\x5c", end_data, sizeof(end_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/ab\x83\x5c" "cd.bin", middle_data, sizeof(middle_data) - 1u,
          NK_XB_COMPRESSION_NONE },
        { "data/\x8f\x5c/in.bin", nested_data, sizeof(nested_data) - 1u,
          NK_XB_COMPRESSION_NONE },
        { "data/\x83\x41.bin", upper_data, sizeof(upper_data) - 1u, NK_XB_COMPRESSION_NONE },
        /* A trail 0x7c is the ASCII '|' a standalone name byte may not be. */
        { "data/\x83\x7c.bin", bar_data, sizeof(bar_data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer archive = make_archive(entries, 6u, false);
    NkXbArchive parsed;
    char error[256];
    assert(nk_xb_open_memory(archive.data, archive.size, "trail.xb", false, NULL,
                             &parsed, error, sizeof(error)) == NK_OK);
    nk_xb_close(&parsed);

    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_memory(&vfs, archive.data, archive.size, "trail.xb",
                                       false, -1, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_count(&vfs) == 1u);
    assert(sr_archive_vfs_entry_count(&vfs) == 6u);

    SrArchiveFile file;
    /* The member's own spelling and the guest's key both open it: the guest's key of
     * disc0:/.../DATA\<name> folds the ASCII letters and the '\' separator and keeps
     * each pair (sr_vfs_fold_guest_key). */
    assert(sr_archive_vfs_lookup(&vfs, "data/\x95\x5c", -2, &file));
    assert(file.size == sizeof(end_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "DATA\\" "\x95\x5c", -2, &file));
    assert(file.size == sizeof(end_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "DATA/AB\x83\x5c" "CD.BIN", -2, &file));
    assert(file.size == sizeof(middle_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data\\" "ab\x83\x5c" "cd.bin", -2, &file));
    assert(file.size == sizeof(middle_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data/\x8f\x5c/in.bin", -2, &file));
    assert(file.size == sizeof(nested_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "DATA\\" "\x8f\x5c\\IN.BIN", -2, &file));
    assert(file.size == sizeof(nested_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data/\x83\x41.BIN", -2, &file));
    assert(file.size == sizeof(upper_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data/\x83\x7c.bin", -2, &file));
    assert(file.size == sizeof(bar_data) - 1u);
    /* The trail byte is not a separator, so the name is not a directory prefix. */
    assert(!sr_archive_vfs_lookup(&vfs, "data/ab\x83", -2, &file));
    /* A '/' after a lead byte separates, and a trail letter is not folded: these name
     * other paths, which this archive does not hold. */
    assert(!sr_archive_vfs_lookup(&vfs, "data/\x95/", -2, &file));
    assert(!sr_archive_vfs_lookup(&vfs, "data/ab\x83/cd.bin", -2, &file));
    assert(!sr_archive_vfs_lookup(&vfs, "data/\x8f//in.bin", -2, &file));
    assert(!sr_archive_vfs_lookup(&vfs, "data/\x83" "a.bin", -2, &file));

    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "data", -2, &list) == 1);
    assert(list.exists && list.count == 6u && list.skipped == 0u);
    const SrVfsDirEntry *child = archive_list_find(&list, "\x95\x5c");
    assert(child && !child->is_dir && child->size == sizeof(end_data) - 1u);
    child = archive_list_find(&list, "ab\x83\x5c" "cd.bin");
    assert(child && !child->is_dir && child->size == sizeof(middle_data) - 1u);
    child = archive_list_find(&list, "\x8f\x5c");
    assert(child && child->is_dir);
    child = archive_list_find(&list, "\x83\x41.bin");
    assert(child && !child->is_dir && child->size == sizeof(upper_data) - 1u);
    sr_vfs_dirlist_destroy(&list);

    /* A directory whose name ends in a trail 0x5c lists its own children, whether the
     * guest names it with or without a trailing separator, with either separator. */
    const char *nested_dirs[] = { "data/\x8f\x5c", ("data\\" "\x8f\x5c\\"), "/data/\x8f\x5c/",
                                  "DATA/\x8f\x5c//" };
    for (size_t i = 0; i < sizeof(nested_dirs) / sizeof(nested_dirs[0]); i++) {
        sr_vfs_dirlist_init(&list);
        assert(sr_archive_vfs_list_dir(&vfs, nested_dirs[i], -2, &list) == 1);
        assert(list.exists && list.count == 1u);
        child = archive_list_find(&list, "in.bin");
        assert(child && !child->is_dir && child->size == sizeof(nested_data) - 1u);
        sr_vfs_dirlist_destroy(&list);
    }
    /* The spelling with the lead byte alone before a separator names a directory this
     * archive does not hold. */
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "data/\x8f/", -2, &list) == 1);
    assert(!list.exists && list.count == 0u);
    sr_vfs_dirlist_destroy(&list);

    sr_archive_vfs_destroy(&vfs);
    free(archive.data);
    printf("[XB_TEST] archive VFS Shift-JIS trail 0x5c members PASSED\n");
}

/* Audit 2026-11-17 F-27cbd9cd: 0x83 0x41 (katakana A) and 0x83 0x61 (katakana DI) are two
 * characters, so an archive holding both opens each member by its own name and lists both.
 * Before, the archive key folded the trail 0x41 to 0x61, both names gave one key, the
 * second member could never be opened and the listing dropped one name. */
static void test_archive_vfs_sjis_kana_pairs_stay_distinct(void) {
    static const uint8_t a_data[] = "katakana a";
    static const uint8_t di_data[] = "katakana di, a longer member";
    const FixtureEntry entries[2] = {
        { "data/\x83\x41.bin", a_data, sizeof(a_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/\x83\x61.bin", di_data, sizeof(di_data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer archive = make_archive(entries, 2u, false);
    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_memory(&vfs, archive.data, archive.size, "kana.xb",
                                       false, -1, NULL) == NK_OK);
    assert(sr_archive_vfs_entry_count(&vfs) == 2u);

    /* The keys the guest gives for disc0:/PSP_GAME/USRDIR/DATA/<name> (the directory
     * folds, the pair does not). */
    SrArchiveFile a_file, di_file;
    assert(sr_archive_vfs_lookup(&vfs, "data/\x83\x41.bin", -2, &a_file));
    assert(sr_archive_vfs_lookup(&vfs, "DATA/\x83\x61.BIN", -2, &di_file));
    if (a_file.entry_index == di_file.entry_index) {
        fprintf(stderr, "[XB_TEST] both kana names open member %zu\n", a_file.entry_index);
    }
    assert(a_file.entry_index != di_file.entry_index);
    assert(a_file.size == sizeof(a_data) - 1u);
    assert(di_file.size == sizeof(di_data) - 1u);

    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "data", -2, &list) == 1);
    if (list.count != 2u) {
        fprintf(stderr, "[XB_TEST] the kana listing holds %zu names\n", list.count);
    }
    assert(list.exists && list.count == 2u && list.skipped == 0u);
    const SrVfsDirEntry *child = archive_list_find(&list, "\x83\x41.bin");
    assert(child && !child->is_dir && child->size == sizeof(a_data) - 1u);
    child = archive_list_find(&list, "\x83\x61.bin");
    assert(child && !child->is_dir && child->size == sizeof(di_data) - 1u);
    sr_vfs_dirlist_destroy(&list);

    sr_archive_vfs_destroy(&vfs);
    free(archive.data);
    printf("[XB_TEST] archive VFS Shift-JIS kana pairs stay distinct PASSED\n");
}

/* Two unnumbered archives that hold the same member: open and the directory listing
 * pick the same one, the first mount, so the size sceIoDread reports is the size of the
 * file sceIoOpen serves. */
static void test_archive_vfs_duplicate_unqualified_member_first_mount_wins(void) {
    static const uint8_t first_data[] = "first mount";
    static const uint8_t second_data[] = "second mount, longer";
    const FixtureEntry first_entry = {
        "data/x.bin", first_data, sizeof(first_data) - 1u, NK_XB_COMPRESSION_NONE
    };
    const FixtureEntry second_entry = {
        "DATA/X.BIN", second_data, sizeof(second_data) - 1u, NK_XB_COMPRESSION_NONE
    };
    ByteBuffer first = make_archive(&first_entry, 1u, false);
    ByteBuffer second = make_archive(&second_entry, 1u, false);
    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_memory(&vfs, first.data, first.size, "a.xb", false, -1,
                                       NULL) == NK_OK);
    assert(sr_archive_vfs_mount_memory(&vfs, second.data, second.size, "b.xb", false, -1,
                                       NULL) == NK_OK);

    SrArchiveFile file;
    assert(sr_archive_vfs_lookup(&vfs, "data/x.bin", -2, &file));
    assert(file.mount_index == 0u && file.size == sizeof(first_data) - 1u);
    uint8_t output[64];
    size_t output_size = 0;
    assert(sr_archive_vfs_read(&vfs, &file, 0u, output, sizeof(output), &output_size) == NK_OK);
    assert(output_size == sizeof(first_data) - 1u);
    assert(memcmp(output, first_data, output_size) == 0);

    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "data", -2, &list) == 1);
    assert(list.count == 1u);
    const SrVfsDirEntry *child = archive_list_find(&list, "x.bin");
    assert(child && !child->is_dir && child->size == file.size);
    sr_vfs_dirlist_destroy(&list);

    sr_archive_vfs_destroy(&vfs);
    free(first.data);
    free(second.data);
    printf("[XB_TEST] archive VFS duplicate unqualified member: open and listing agree PASSED\n");
}

/* A compressed member larger than the cache's byte budget is decoded once for a run of
 * sequential small reads (the HLE read loops split one sceIoRead into 4 KiB pieces),
 * not once per piece. */
static void test_archive_vfs_oversize_member_decoded_once(void) {
    uint8_t member[96];
    for (size_t i = 0; i < sizeof(member); i++) member[i] = (uint8_t)(i * 7u + 3u);
    static const uint8_t small_data[] = "small lzs member";
    const FixtureEntry entries[2] = {
        { "data/big.bin", member, sizeof(member), NK_XB_COMPRESSION_LZS },
        { "data/small.bin", small_data, sizeof(small_data) - 1u, NK_XB_COMPRESSION_LZS }
    };
    ByteBuffer bytes = make_archive(entries, 2u, false);
    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_configure(&vfs, 32u, 4u));
    assert(sr_archive_vfs_mount_memory(&vfs, bytes.data, bytes.size, "big.xb", false, -1,
                                       NULL) == NK_OK);
    SrArchiveFile big;
    SrArchiveFile small;
    assert(sr_archive_vfs_lookup(&vfs, "data/big.bin", -2, &big));
    assert(sr_archive_vfs_lookup(&vfs, "data/small.bin", -2, &small));
    assert(big.size == sizeof(member));

    uint8_t output[sizeof(member)];
    for (size_t offset = 0; offset < sizeof(member); offset += 8u) {
        size_t output_size = 0;
        assert(sr_archive_vfs_read(&vfs, &big, offset, output + offset, 8u,
                                   &output_size) == NK_OK);
        assert(output_size == 8u);
    }
    assert(memcmp(output, member, sizeof(member)) == 0);
    assert(sr_archive_vfs_decode_count(&vfs) == 1u);
    /* The oversize member stays outside the cache's byte budget. */
    assert(sr_archive_vfs_cache_bytes(&vfs) == 0u);

    /* A cached small member does not evict the oversize one. */
    size_t small_size = 0;
    assert(sr_archive_vfs_read(&vfs, &small, 0u, output, sizeof(output), &small_size) == NK_OK);
    assert(small_size == sizeof(small_data) - 1u && memcmp(output, small_data, small_size) == 0);
    assert(sr_archive_vfs_decode_count(&vfs) == 2u);
    size_t tail_size = 0;
    assert(sr_archive_vfs_read(&vfs, &big, 90u, output, sizeof(output), &tail_size) == NK_OK);
    assert(tail_size == 6u && memcmp(output, member + 90u, 6u) == 0);
    assert(sr_archive_vfs_decode_count(&vfs) == 2u);

    sr_archive_vfs_destroy(&vfs);
    free(bytes.data);
    printf("[XB_TEST] archive VFS oversize compressed member decoded once PASSED\n");
}

static void test_archive_vfs_precedence(void) {
    static const uint8_t unqualified_data[] = "unqualified";
    static const uint8_t variant_two_data[] = "variant-two-first";
    static const uint8_t variant_two_again_data[] = "variant-two-second";
    static const uint8_t variant_zero_data[] = "variant-zero";
    const FixtureEntry unqualified_entry = {
        "Data/Shared.BIN", unqualified_data, sizeof(unqualified_data) - 1u,
        NK_XB_COMPRESSION_NONE
    };
    const FixtureEntry variant_two_entry = {
        "data/shared.bin", variant_two_data, sizeof(variant_two_data) - 1u,
        NK_XB_COMPRESSION_NONE
    };
    const FixtureEntry variant_two_again_entry = {
        "DATA/SHARED.BIN", variant_two_again_data, sizeof(variant_two_again_data) - 1u,
        NK_XB_COMPRESSION_NONE
    };
    const FixtureEntry variant_zero_entry = {
        "data/shared.bin", variant_zero_data, sizeof(variant_zero_data) - 1u,
        NK_XB_COMPRESSION_NONE
    };
    ByteBuffer archives[4] = { { 0 }, { 0 }, { 0 }, { 0 } };
    archives[0] = make_archive(&unqualified_entry, 1u, false);
    archives[1] = make_archive(&variant_two_entry, 1u, false);
    archives[2] = make_archive(&variant_two_again_entry, 1u, false);
    archives[3] = make_archive(&variant_zero_entry, 1u, false);

    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_mount_memory(&vfs, archives[0].data, archives[0].size,
                                       "shared.xb", false, -1, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_memory(&vfs, archives[1].data, archives[1].size,
                                       "shared.xb2", false, 2, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_memory(&vfs, archives[2].data, archives[2].size,
                                       "shared.xb2", false, 2, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_memory(&vfs, archives[3].data, archives[3].size,
                                       "shared.xb0", false, 0, NULL) == NK_OK);
    assert(sr_archive_vfs_index_sort_count(&vfs) == 0u);
    assert(sr_archive_vfs_finalize(&vfs));
    assert(sr_archive_vfs_index_sort_count(&vfs) == 1u);

    SrArchiveFile file;
    assert(sr_archive_vfs_lookup(&vfs, "DaTa/ShArEd.BiN", -2, &file));
    assert(file.mount_index == 0u && file.size == sizeof(unqualified_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data/shared.bin", 2, &file));
    assert(file.mount_index == 1u && file.size == sizeof(variant_two_data) - 1u);
    assert(sr_archive_vfs_lookup(&vfs, "data/shared.bin", 0, &file));
    assert(file.mount_index == 3u && file.size == sizeof(variant_zero_data) - 1u);

    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "DATA", -2, &list) == 1);
    assert(list.exists && list.count == 1u);
    assert(archive_list_has(&list, "Shared.BIN"));
    sr_vfs_dirlist_destroy(&list);
    assert(sr_archive_vfs_index_sort_count(&vfs) == 1u);

    sr_archive_vfs_destroy(&vfs);
    for (size_t i = 0; i < sizeof(archives) / sizeof(archives[0]); i++) {
        free(archives[i].data);
    }
}

static void test_archive_vfs_provider(void) {
    static const uint8_t raw_data[] = "raw archive bytes";
    static const uint8_t lzs_data[] = "lzs archive bytes";
    static const uint8_t huf_data[] = "huffman archive bytes";
    const FixtureEntry entries[] = {
        { "data/menu/raw.bin", raw_data, sizeof(raw_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "data/menu/lzs.bin", lzs_data, sizeof(lzs_data) - 1u, NK_XB_COMPRESSION_LZS },
        { "data/menu/nested/huffman.bin", huf_data, sizeof(huf_data) - 1u, NK_XB_COMPRESSION_HUFFMAN }
    };
    ByteBuffer bytes = make_archive(entries, 3, false);
    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    assert(sr_archive_vfs_configure(&vfs, 32u, 1u));
    assert(sr_archive_vfs_mount_memory(&vfs, bytes.data, bytes.size, "fixture.xb", false,
                                       -1, NULL) == NK_OK);
    assert(sr_archive_vfs_mount_count(&vfs) == 1u);
    assert(sr_archive_vfs_entry_count(&vfs) == 3u);
    SrArchiveFile file;
    assert(sr_archive_vfs_lookup(&vfs, "data/menu/raw.bin", -2, &file));
    uint8_t output[64];
    size_t output_size = 0;
    assert(sr_archive_vfs_read(&vfs, &file, 4u, output, 7u, &output_size) == NK_OK);
    assert(output_size == 7u);
    assert(memcmp(output, raw_data + 4u, 7u) == 0);
    assert(sr_archive_vfs_read(&vfs, &file, sizeof(raw_data) - 2u, output, 20u,
                               &output_size) == NK_OK);
    assert(output_size == 1u && output[0] == raw_data[sizeof(raw_data) - 2u]);
    assert(sr_archive_vfs_lookup(&vfs, "data/menu/lzs.bin", -2, &file));
    assert(sr_archive_vfs_read(&vfs, &file, 0u, output, sizeof(output), &output_size) == NK_OK);
    assert(output_size == sizeof(lzs_data) - 1u);
    assert(memcmp(output, lzs_data, output_size) == 0);
    assert(sr_archive_vfs_lookup(&vfs, "data/menu/nested/huffman.bin", -2, &file));
    assert(sr_archive_vfs_read(&vfs, &file, 0u, output, sizeof(output), &output_size) == NK_OK);
    assert(output_size == sizeof(huf_data) - 1u);
    assert(memcmp(output, huf_data, output_size) == 0);
    assert(sr_archive_vfs_cache_bytes(&vfs) <= 32u);
    assert(sr_archive_vfs_cache_entry_count(&vfs) <= 1u);

    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    assert(sr_archive_vfs_list_dir(&vfs, "data/menu", -2, &list) == 1);
    assert(list.exists && list.count == 3u);
    assert(archive_list_has(&list, "raw.bin"));
    assert(archive_list_has(&list, "lzs.bin"));
    assert(archive_list_has(&list, "nested"));
    sr_vfs_dirlist_destroy(&list);

    int variant = 0;
    assert(sr_archive_variant_from_name("fixture.xb", &variant) && variant == -1);
    assert(sr_archive_variant_from_name("fixture.xb0", &variant) && variant == 0);
    assert(sr_archive_variant_from_name("fixture.xb12", &variant) && variant == 12);
    assert(!sr_archive_variant_from_name("fixture.xb2147483648", &variant));
    assert(!sr_archive_variant_from_name("fixture.xb.d", &variant));

    SrVfsDirList missing_variant;
    sr_vfs_dirlist_init(&missing_variant);
    assert(sr_archive_vfs_list_dir(&vfs, "data/menu", 1, &missing_variant) == 1);
    assert(missing_variant.exists && missing_variant.count == 0u);
    sr_vfs_dirlist_destroy(&missing_variant);

    SrArchiveVfs malformed;
    sr_archive_vfs_init(&malformed);
    const uint8_t truncated[] = { 0x78, 0x65, 0x00, 0x01, 0x01, 0x00, 0x00 };
    assert(sr_archive_vfs_mount_memory(&malformed, truncated, sizeof(truncated),
                                       "truncated.xb", false, -1, NULL) != NK_OK);
    assert(sr_archive_vfs_entry_count(&malformed) == 0u);
    sr_archive_vfs_destroy(&malformed);
    sr_archive_vfs_destroy(&vfs);
    free(bytes.data);
    printf("[ARCHIVE_VFS] read equivalence, partial seek, listing, cache, and rejection PASSED\n");
}

static void test_archive_vfs_many_members(void) {
    const size_t member_count = 2048u;
    FixtureEntry *entries = (FixtureEntry *)calloc(member_count, sizeof(*entries));
    uint8_t *payload = (uint8_t *)malloc(member_count);
    char (*paths)[32] = (char (*)[32])calloc(member_count, sizeof(*paths));
    assert(entries != NULL && payload != NULL && paths != NULL);
    for (size_t i = 0; i < member_count; i++) {
        snprintf(paths[i], sizeof(paths[i]), "data/gen/file%04zu.bin", i);
        payload[i] = (uint8_t)(i & 0xffu);
        entries[i].path = paths[i];
        entries[i].data = payload + i;
        entries[i].size = 1u;
        entries[i].compression = NK_XB_COMPRESSION_NONE;
    }
    ByteBuffer bytes = make_archive(entries, member_count, false);
    SrArchiveVfs vfs;
    sr_archive_vfs_init(&vfs);
    clock_t started = clock();
    assert(sr_archive_vfs_mount_memory(&vfs, bytes.data, bytes.size, "many.xb", false,
                                       -1, NULL) == NK_OK);
    clock_t finished = clock();
    assert(sr_archive_vfs_entry_count(&vfs) == member_count);
    SrArchiveFile file;
    assert(sr_archive_vfs_lookup(&vfs, paths[member_count - 1u], -2, &file));
    assert(file.size == 1u);
    printf("[ARCHIVE_VFS] indexed %zu synthetic members in %.3f CPU seconds\n",
           member_count, (double)(finished - started) / CLOCKS_PER_SEC);
    sr_archive_vfs_destroy(&vfs);
    free(bytes.data);
    free(paths);
    free(payload);
    free(entries);
}

/* ------------------------------------------------------------------------- */
/* Title staging transaction (player_stage_title)                             */
/* ------------------------------------------------------------------------- */

/* A source-owned disc in the archive layout: PSP_GAME/SYSDIR/EBOOT.BIN and,
 * below USRDIR, either xbdata/assets.xb (the archive-format title shape) or
 * an unrelated folder (a disc that lacks the title's data folder). */
static void write_title_fixture_iso(const char *path, bool with_xbdata,
                                    const ByteBuffer *xb) {
    const size_t image_size = 32u * 2048u;
    uint8_t *image = (uint8_t *)calloc(1, image_size);
    assert(image != NULL);
    uint8_t *pvd = image + 16u * 2048u;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    const uint8_t root_name = 0;
    iso_record(pvd + 156, 17, 2048, 2, &root_name, 1);
    static const uint8_t other_data[] = "unrelated synthetic file";
    const IsoFixtureChild root_children[] = { { "PSP_GAME", 18, 2048, 2 } };
    const IsoFixtureChild psp_children[] = {
        { "SYSDIR", 19, 2048, 2 },
        { "USRDIR", 20, 2048, 2 }
    };
    const IsoFixtureChild sys_children[] = { { "EBOOT.BIN", 21, 4, 0 } };
    const IsoFixtureChild usr_children[] = {
        { with_xbdata ? "xbdata" : "other", 22, 2048, 2 }
    };
    const IsoFixtureChild data_children[] = {
        { with_xbdata ? "assets.xb" : "readme.bin", 23,
          with_xbdata ? (uint32_t)xb->size : (uint32_t)(sizeof(other_data) - 1u), 0 }
    };
    iso_directory(image + 17u * 2048u, 17, 17, root_children, 1);
    iso_directory(image + 18u * 2048u, 18, 17, psp_children, 2);
    iso_directory(image + 19u * 2048u, 19, 18, sys_children, 1);
    iso_directory(image + 20u * 2048u, 20, 18, usr_children, 1);
    iso_directory(image + 22u * 2048u, 22, 20, data_children, 1);
    memcpy(image + 21u * 2048u, "BOOT", 4);
    if (with_xbdata) {
        assert(xb->size < 2048u);
        memcpy(image + 23u * 2048u, xb->data, xb->size);
    } else {
        memcpy(image + 23u * 2048u, other_data, sizeof(other_data) - 1u);
    }
    write_file_bytes(path, image, image_size);
    free(image);
}

/* Another write time, with the bytes as they are. */
static void title_age_file(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[NATIVE_TEST_PATH_MAX];
    ULARGE_INTEGER ticks;
    FILETIME time;
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, NATIVE_TEST_PATH_MAX) > 0);
    HANDLE file = CreateFileW(wide, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    ticks.QuadPart = (1700000000ull + 11644473600ull) * 10000000ull;
    time.dwLowDateTime = ticks.LowPart;
    time.dwHighDateTime = ticks.HighPart;
    assert(SetFileTime(file, NULL, NULL, &time));
    assert(CloseHandle(file));
#else
    const struct timespec times[2] = {{1700000000, 0}, {1700000000, 0}};
    assert(utimensat(AT_FDCWD, path, times, 0) == 0);
#endif
}

static void title_join(char *out, size_t out_size, const char *root,
                       const char *relative) {
    int written = snprintf(out, out_size, "%s%c%s", root,
                           nk_platform_path_separator(), relative);
    assert(written > 0 && (size_t)written < out_size);
    for (char *p = out + strlen(root) + 1u; *p; p++) {
        if (*p == '/' || *p == '\\') *p = nk_platform_path_separator();
    }
}

static void title_kept_tree(char *out, size_t out_size, const char *tree, int number) {
    int written = snprintf(out, out_size, "%s.kept-%d", tree, number);
    assert(written > 0 && (size_t)written < out_size);
}

static bool title_cancel_always(void *userdata) {
    (void)userdata;
    return true;
}

typedef struct {
    char user_data_root[NATIVE_TEST_PATH_MAX];
    char games_root[NATIVE_TEST_PATH_MAX];
    char final_root[NATIVE_TEST_PATH_MAX];
    char staging_root[NATIVE_TEST_PATH_MAX];
    char retired_root[NATIVE_TEST_PATH_MAX];
    char lock_path[NATIVE_TEST_PATH_MAX];
} TitleStagePaths;

static void title_stage_paths(const char *user_data_root, const char *disc_id,
                              TitleStagePaths *paths) {
    char name[96];
    snprintf(paths->user_data_root, sizeof(paths->user_data_root), "%s", user_data_root);
    title_join(paths->games_root, sizeof(paths->games_root), user_data_root, "games");
    title_join(paths->final_root, sizeof(paths->final_root), paths->games_root, disc_id);
    snprintf(name, sizeof(name), ".staging_%s", disc_id);
    title_join(paths->staging_root, sizeof(paths->staging_root), paths->games_root, name);
    snprintf(name, sizeof(name), ".staging_%s.retired", disc_id);
    title_join(paths->retired_root, sizeof(paths->retired_root), paths->games_root, name);
    snprintf(name, sizeof(name), ".staging_%s.lock", disc_id);
    title_join(paths->lock_path, sizeof(paths->lock_path), paths->games_root, name);
}

static NkResult run_title_stage(const PlayerStageTitleRequest *request,
                                const PlayerStageCallbacks *callbacks,
                                PlayerStageSummary *summary,
                                PlayerStageTitleOutcome *outcome,
                                char *prepared_root, size_t prepared_root_size,
                                char *message, size_t message_size) {
    NkResult result = player_stage_title(request, callbacks, summary, outcome,
                                         prepared_root, prepared_root_size,
                                         message, message_size);
    printf("[XB_TEST] player_stage_title(%s) -> %d %s\n", request->disc_id,
           (int)result, message[0] ? message : "(no message)");
    return result;
}

static void add_file_during_copy(const char *current_path, int percent,
                                 size_t files_extracted, size_t total_files, void *userdata) {
    (void)current_path; (void)percent; (void)files_extracted; (void)total_files;
    if (nk_platform_path_missing(userdata)) write_file_bytes(userdata, "mine", 4);
}

static void count_stage_progress(const char *current_path, int percent,
                                 size_t files_extracted, size_t total_files,
                                 void *userdata) {
    (void)current_path; (void)percent; (void)files_extracted; (void)total_files;
    ++*(size_t *)userdata;
}

typedef struct {
    size_t calls;
    size_t total_files;
    size_t last_files_extracted;
    bool saw_progress;
    bool total_is_stable;
    bool files_are_monotonic;
    bool files_fit_total;
} TitleStageProgressCapture;

static void capture_title_stage_progress(const char *current_path, int percent,
                                         size_t files_extracted,
                                         size_t total_files, void *userdata) {
    (void)current_path;
    (void)percent;
    TitleStageProgressCapture *capture = (TitleStageProgressCapture *)userdata;
    assert(capture != NULL);
    if (!capture->saw_progress) {
        capture->saw_progress = true;
        capture->total_files = total_files;
    } else {
        if (capture->total_files != total_files) capture->total_is_stable = false;
        if (files_extracted < capture->last_files_extracted)
            capture->files_are_monotonic = false;
    }
    if (files_extracted > total_files) capture->files_fit_total = false;
    capture->last_files_extracted = files_extracted;
    capture->calls++;
}

#if !defined(_WIN32) && !defined(_WIN64)
/* A second process holds the title's lock for the busy case; the nested
 * staging below covers a second staging inside this process. */
static pid_t hold_lock_in_child(const char *lock_path, int *release_fd) {
    int ready[2];
    int release[2];
    assert(pipe(ready) == 0 && pipe(release) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(ready[0]);
        close(release[1]);
        int fd = open(lock_path, O_RDWR | O_CREAT, 0600);
        char status = (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0) ? 'L' : 'F';
        if (write(ready[1], &status, 1) != 1) _exit(2);
        char ignored;
        ssize_t got = read(release[0], &ignored, 1);
        (void)got;
        _exit(0);
    }
    close(ready[1]);
    close(release[0]);
    char status = 0;
    assert(read(ready[0], &status, 1) == 1 && status == 'L');
    close(ready[0]);
    *release_fd = release[1];
    return child;
}
#endif

/* A staging of the same title started while one is running in this process
 * (from its progress callback, so the lock is held) must be refused as busy,
 * not allowed to share and discard the running staging's tree. */
typedef struct {
    const PlayerStageTitleRequest *request;
    bool ran;
    NkResult result;
    char message[1024];
} NestedTitleStage;

static void nested_title_stage_progress(const char *current_path, int percent,
                                        size_t files_extracted, size_t total_files,
                                        void *userdata) {
    (void)current_path; (void)percent; (void)files_extracted; (void)total_files;
    NestedTitleStage *nested = (NestedTitleStage *)userdata;
    if (nested->ran) return;
    nested->ran = true;
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    nested->result = run_title_stage(nested->request, NULL, &summary, &outcome,
                                     prepared_root, sizeof(prepared_root),
                                     nested->message, sizeof(nested->message));
}

static void test_title_staging_transaction(void) {
    native_test_create_root("xb-title-stage");
    native_test_isolate_user_data_roots();
    /* The staging route also looks for already-dumped support PRXs in the
     * user's emulator folders; point every such location into the run root so
     * nothing from the real profile can enter the fixture trees. */
    native_test_set_env("APPDATA", native_test_get_root());
    native_test_set_env("USERPROFILE", native_test_get_root());

    static const uint8_t raw_data[] = "staged native XB data";
    static const uint8_t audio_data[] = "synthetic sound";
    const FixtureEntry xb_entries[] = {
        { "data/raw.bin", raw_data, sizeof(raw_data) - 1, NK_XB_COMPRESSION_NONE },
        { "data/sound/theme.sgd", audio_data, sizeof(audio_data) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer xb = make_archive(xb_entries, sizeof(xb_entries) / sizeof(xb_entries[0]), false);

    char iso_path[NATIVE_TEST_PATH_MAX];
    char missing_iso_path[NATIVE_TEST_PATH_MAX];
    char user_data_root[NATIVE_TEST_PATH_MAX];
    title_join(iso_path, sizeof(iso_path), native_test_get_root(), "archive-title.iso");
    title_join(missing_iso_path, sizeof(missing_iso_path), native_test_get_root(),
               "archive-title-without-data.iso");
    title_join(user_data_root, sizeof(user_data_root), native_test_get_root(), "user-data");
    write_title_fixture_iso(iso_path, true, &xb);
    write_title_fixture_iso(missing_iso_path, false, &xb);
    free(xb.data);

    static const char *const whole_usrdir[] = { "." };
    PlayerStageTitleRequest request;
    memset(&request, 0, sizeof(request));
    request.iso_path = iso_path;
    request.user_data_root = user_data_root;
    request.disc_id = "TEST90001";
    request.disc_version = "1.00";
    request.loose_content_roots = whole_usrdir;
    request.loose_content_root_count = 1;
    request.data_root = "xbdata";
    TitleStagePaths paths;
    title_stage_paths(user_data_root, request.disc_id, &paths);

    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    char path[NATIVE_TEST_PATH_MAX];

    /* 1. First staging extracts, validates and promotes in one step. */
    TitleStageProgressCapture progress = { 0 };
    progress.total_is_stable = true;
    progress.files_are_monotonic = true;
    progress.files_fit_total = true;
    PlayerStageCallbacks progress_callbacks = {
        NULL, capture_title_stage_progress, &progress
    };
    assert(run_title_stage(&request, &progress_callbacks, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    bool lock_remains_after_success = nk_platform_file_exists(paths.lock_path);
    if (!progress.total_is_stable)
        fprintf(stderr, "[XB_TEST] staging progress total changed during one ISO copy\n");
    if (lock_remains_after_success)
        fprintf(stderr, "[XB_TEST] successful POSIX staging left its lock file behind\n");
    assert(progress.calls > 0 && progress.saw_progress);
    assert(progress.total_is_stable);
    assert(progress.files_are_monotonic && progress.files_fit_total);
    assert(progress.total_files == 2 && progress.last_files_extracted == 2);
    assert(!lock_remains_after_success);
    assert(strcmp(prepared_root, paths.final_root) == 0);
    assert(summary.extracted_asset_count == 2 && summary.extracted_audio_count == 1);
    title_join(path, sizeof(path), paths.final_root, "EBOOT.BIN");
    assert(nk_platform_file_exists(path));
    title_join(path, sizeof(path), paths.final_root, "xbdata/assets.xb.d/data/raw.bin");
    assert(nk_platform_file_exists(path));
    title_join(path, sizeof(path), paths.final_root, "EXTRACTED/staging-record.txt");
    assert(nk_platform_file_exists(path));
    assert(!nk_platform_dir_exists(paths.staging_root));
    assert(!nk_platform_dir_exists(paths.retired_root));

    /* 2. Staging again is idempotent: the complete tree is reused (a marker
     * placed in it survives) and its counts come back from the record. */
    char marker[NATIVE_TEST_PATH_MAX];
    title_join(marker, sizeof(marker), paths.final_root, "reuse-marker.bin");
    write_file_bytes(marker, "kept", 4);
    PlayerStageSummary reused;
    assert(run_title_stage(&request, NULL, &reused, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(memcmp(&reused, &summary, sizeof(summary)) == 0);
    assert(nk_platform_file_exists(marker));

    /* 2b. An image patched in place, with its size unchanged, is extracted again (#5570). A record
     * an older version wrote has no write time, and its tree is still reused. */
    {
        char record[NATIVE_TEST_PATH_MAX], text[4096], *line;
        assert(!player_stage_image_changed(paths.final_root, request.iso_path));
        title_age_file(request.iso_path);
        assert(player_stage_image_changed(paths.final_root, request.iso_path));
        /* #6396: a file that setup didn't put there stays in the old folder, one that arrives
         * during the copy included, and the message names that folder. */
        char kept_root[NATIVE_TEST_PATH_MAX];
        title_kept_tree(kept_root, sizeof(kept_root), paths.final_root, 1);
        title_join(path, sizeof(path), paths.final_root, "xbdata/assets.xb.d/data/mine.bin");
        PlayerStageCallbacks adding = { NULL, add_file_during_copy, path };
        assert(run_title_stage(&request, &adding, &reused, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_OK);
        assert(outcome == PLAYER_STAGE_TITLE_STAGED && strstr(message, kept_root));
        assert(!nk_platform_file_exists(path) && !nk_platform_dir_exists(paths.retired_root));
        title_join(path, sizeof(path), kept_root, "xbdata/assets.xb.d/data/mine.bin");
        assert(nk_platform_get_file_size(path) == 4);
        title_join(path, sizeof(path), kept_root, "reuse-marker.bin");
        assert(nk_platform_get_file_size(path) == 4);
        assert(native_test_remove_tree(kept_root));
        /* An old folder with nothing else in it goes, without a message. */
        request.disc_version = "1.01";
        assert(run_title_stage(&request, NULL, &reused, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_OK);
        assert(outcome == PLAYER_STAGE_TITLE_STAGED && !message[0]);
        request.disc_version = "1.00";
        assert(run_title_stage(&request, NULL, &reused, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_OK);
        assert(outcome == PLAYER_STAGE_TITLE_STAGED && !message[0]);
        assert(!nk_platform_dir_exists(kept_root) && !nk_platform_dir_exists(paths.retired_root));
        assert(!nk_platform_file_exists(marker));
        assert(!player_stage_image_changed(paths.final_root, request.iso_path));

        title_join(record, sizeof(record), paths.final_root, "EXTRACTED/staging-record.txt");
        FILE *file = fopen(record, "rb");
        assert(file != NULL);
        size_t length = fread(text, 1, sizeof(text) - 1u, file);
        assert(fclose(file) == 0 && length < sizeof(text) - 1u);
        text[length] = '\0';
        line = strstr(text, "\niso_time=");
        assert(line != NULL);
        char *next = strchr(line + 1, '\n');
        assert(next != NULL);
        memmove(line, next, strlen(next) + 1u);
        write_file_bytes(record, text, strlen(text));
        write_file_bytes(marker, "kept", 4);
        assert(!player_stage_image_changed(paths.final_root, request.iso_path));
        assert(run_title_stage(&request, NULL, &reused, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_OK);
        assert(outcome == PLAYER_STAGE_TITLE_REUSED && nk_platform_file_exists(marker));
        assert(nk_remove_utf8(marker) == 0);
    }

    /* 3. What an interrupted run leaves (an unpromoted staging tree and a
     * replaced tree not yet removed) is never promoted. The first is cleared, the
     * second too unless it has a file of the player's. */
    title_join(path, sizeof(path), paths.staging_root, "partial.bin");
    assert(nk_platform_mkdir_p(paths.staging_root));
    write_file_bytes(path, "partial", 7);
    title_join(path, sizeof(path), paths.retired_root, "old.bin");
    assert(nk_platform_mkdir_p(paths.retired_root));
    write_file_bytes(path, "old", 3);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(!nk_platform_dir_exists(paths.staging_root));
    assert(!nk_platform_dir_exists(paths.retired_root));
    char kept_tree[NATIVE_TEST_PATH_MAX];
    title_kept_tree(kept_tree, sizeof(kept_tree), paths.final_root, 1);
    title_join(path, sizeof(path), kept_tree, "old.bin");
    assert(strstr(message, kept_tree) && nk_platform_get_file_size(path) == 3);

    /* An interruption before promotion leaves no game folder at all; the next
     * run clears the partial tree and stages from the start. */
    assert(native_test_remove_tree(paths.final_root));
    title_join(path, sizeof(path), paths.staging_root, "xbdata/partial.bin");
    title_join(marker, sizeof(marker), paths.staging_root, "xbdata");
    assert(nk_platform_mkdir_p(marker));
    write_file_bytes(path, "partial", 7);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    title_join(path, sizeof(path), paths.final_root, "xbdata/partial.bin");
    assert(!nk_platform_file_exists(path));
    title_join(path, sizeof(path), paths.final_root, "xbdata/assets.xb.d/data/raw.bin");
    assert(nk_platform_file_exists(path));
    assert(!nk_platform_dir_exists(paths.staging_root));

    /* 4. A tree from an older build (no staging record, no data folder) is replaced by a complete
     * one. Its different EBOOT.BIN may be the player's, so that folder gets the next free name. */
    assert(native_test_remove_tree(paths.final_root));
    assert(nk_platform_mkdir_p(paths.final_root));
    title_join(path, sizeof(path), paths.final_root, "EBOOT.BIN");
    write_file_bytes(path, "OLD!", 4);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    assert(native_test_remove_tree(kept_tree));
    title_kept_tree(kept_tree, sizeof(kept_tree), paths.final_root, 2);
    title_join(path, sizeof(path), kept_tree, "EBOOT.BIN");
    assert(strstr(message, kept_tree) && nk_platform_get_file_size(path) == 4);
    assert(native_test_remove_tree(kept_tree));
    title_join(path, sizeof(path), paths.final_root, "xbdata/assets.xb.d/data/raw.bin");
    assert(nk_platform_file_exists(path));
    assert(!nk_platform_dir_exists(paths.retired_root));

    /* A different disc revision does not reuse the earlier revision's files. The saves of a game
     * started from the tree itself come along (#5614). */
    char save[NATIVE_TEST_PATH_MAX];
    title_join(save, sizeof(save), paths.final_root, "memstick/PSP/SAVEDATA/TEST");
    assert(nk_platform_mkdir_p(save));
    title_join(save, sizeof(save), paths.final_root, "memstick/PSP/SAVEDATA/TEST/DATA.BIN");
    write_file_bytes(save, "save", 4);
    request.disc_version = "1.01";
    /* Even a source among the saves would move. Check the file the path resolves to. */
    {
        char inside[NATIVE_TEST_PATH_MAX], alias[NATIVE_TEST_PATH_MAX];
        title_join(inside, sizeof(inside), paths.final_root, "memstick/disc.iso");
        assert(rename(iso_path, inside) == 0);
        title_join(alias, sizeof(alias), paths.final_root, "memstick/../memstick/disc.iso");
        request.iso_path = alias;
        assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_ERROR_ALREADY_EXISTS);
        assert(strstr(message, paths.final_root) && nk_platform_file_exists(save));
#if !defined(_WIN32)
        assert(symlink(inside, iso_path) == 0);
        request.iso_path = iso_path;
        assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) == NK_ERROR_ALREADY_EXISTS);
        assert(strstr(message, paths.final_root) && nk_platform_file_exists(save));
        assert(unlink(iso_path) == 0);
#endif
        assert(rename(inside, iso_path) == 0);
        request.iso_path = iso_path;
    }
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    assert(nk_platform_file_exists(save));
    assert(!nk_platform_dir_exists(paths.retired_root));
    /* Saves in a leftover beside a tree without any: the next setup brings them, and does not
     * delete them with the leftover. */
    char moved[NATIVE_TEST_PATH_MAX], left[NATIVE_TEST_PATH_MAX];
    title_join(moved, sizeof(moved), paths.final_root, "memstick");
    title_join(left, sizeof(left), paths.retired_root, "memstick");
    assert(nk_platform_mkdir_p(paths.retired_root));
    assert(rename(moved, left) == 0);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED && nk_platform_file_exists(save));
    assert(!nk_platform_dir_exists(paths.retired_root));
    /* A stop after the old tree was set aside, its saves still in it: the finished new tree is put
     * in place with them. */
    char old_stick[NATIVE_TEST_PATH_MAX], new_stick[NATIVE_TEST_PATH_MAX], kept[NATIVE_TEST_PATH_MAX];
    title_join(old_stick, sizeof(old_stick), paths.retired_root, "memstick");
    title_join(new_stick, sizeof(new_stick), paths.staging_root, "memstick");
    assert(nk_platform_mkdir_p(paths.retired_root));
    assert(rename(moved, old_stick) == 0);
    assert(rename(paths.final_root, paths.staging_root) == 0);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED && nk_platform_file_exists(save));
    /* The same stop with the saves already in the new tree, and then another version is set up:
     * the old tree is put back, and gets them first. */
    assert(nk_platform_mkdir_p(paths.retired_root));
    assert(rename(paths.final_root, paths.staging_root) == 0);
    request.disc_version = "1.02";
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED && nk_platform_file_exists(save));
    assert(!nk_platform_dir_exists(paths.staging_root) && !nk_platform_dir_exists(paths.retired_root));
    /* Saves in both trees: neither goes. */
    assert(nk_platform_mkdir_p(old_stick));
    title_join(kept, sizeof(kept), paths.retired_root, "memstick/OTHER.BIN");
    write_file_bytes(kept, "other", 5);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(nk_platform_file_exists(save) && nk_platform_file_exists(kept));
    request.disc_version = "1.01";
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_ERROR_IO);
    assert(strstr(message, "[STAGE_CLEANUP_BLOCKED]") != NULL);
    assert(nk_platform_file_exists(save) && nk_platform_file_exists(kept));
    assert(native_test_remove_tree(paths.retired_root));
    /* The game was removed after a stop, and only the saves in the unfinished tree stayed. */
    assert(nk_platform_mkdir_p(paths.staging_root));
    assert(rename(moved, new_stick) == 0);
    assert(native_test_remove_tree(paths.final_root));
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED && nk_platform_file_exists(save));
    /* The game was removed and only its saves stayed: adding the disc again keeps them. */
    assert(nk_platform_mkdir_p(paths.staging_root));
    title_join(left, sizeof(left), paths.staging_root, "memstick");
    assert(rename(moved, left) == 0);
    assert(native_test_remove_tree(paths.final_root));
    assert(rename(paths.staging_root, paths.final_root) == 0);
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED && nk_platform_file_exists(save));
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);

    /* 5. A second staging of the same title while one holds its lock is
     * refused with a calm message and changes nothing. */
    title_join(marker, sizeof(marker), paths.final_root, "busy-marker.bin");
    write_file_bytes(marker, "kept", 4);
    title_join(path, sizeof(path), paths.staging_root, "held.bin");
    assert(nk_platform_mkdir_p(paths.staging_root));
    write_file_bytes(path, "held", 4);
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide_lock[NATIVE_TEST_PATH_MAX];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, paths.lock_path, -1,
                               wide_lock, NATIVE_TEST_PATH_MAX) > 0);
    HANDLE holder = CreateFileW(wide_lock, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(holder != INVALID_HANDLE_VALUE);
#else
    int release_fd = -1;
    pid_t holder = hold_lock_in_child(paths.lock_path, &release_fd);
#endif
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(strstr(message, "[STAGE_BUSY]") != NULL);
    assert(prepared_root[0] == '\0');
    assert(nk_platform_file_exists(marker));
    assert(nk_platform_file_exists(path));
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(holder);
#else
    assert(write(release_fd, "x", 1) == 1);
    close(release_fd);
    int child_status = 0;
    assert(waitpid(holder, &child_status, 0) == holder);
#endif
    /* Once the holder is gone the same call proceeds and clears its leftovers. */
    assert(run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(!nk_platform_dir_exists(paths.staging_root));

    /* 5b. A second staging of the same title inside this process, while the
     * first holds the lock, is refused the same way (audit 2026-11-17). */
    {
        PlayerStageTitleRequest nested_request = request;
        nested_request.disc_id = "TEST90005";
        TitleStagePaths nested_paths;
        title_stage_paths(user_data_root, nested_request.disc_id, &nested_paths);
        NestedTitleStage nested;
        memset(&nested, 0, sizeof(nested));
        nested.request = &nested_request;
        PlayerStageCallbacks nesting = { NULL, nested_title_stage_progress, &nested };
        NkResult outer = run_title_stage(&nested_request, &nesting, &summary, &outcome,
                                         prepared_root, sizeof(prepared_root),
                                         message, sizeof(message));
        if (!nested.ran || nested.result != NK_ERROR_ALREADY_EXISTS ||
            strstr(nested.message, "[STAGE_BUSY]") == NULL) {
            fprintf(stderr, "[XB_TEST] nested staging of a running title: ran=%d result=%d %s\n",
                    (int)nested.ran, (int)nested.result, nested.message);
        }
        assert(nested.ran);
        assert(nested.result == NK_ERROR_ALREADY_EXISTS);
        assert(strstr(nested.message, "[STAGE_BUSY]") != NULL);
        assert(outer == NK_OK);
        assert(outcome == PLAYER_STAGE_TITLE_STAGED);
        assert(nk_platform_dir_exists(nested_paths.final_root));
        assert(!nk_platform_dir_exists(nested_paths.staging_root));
    }

    /* 6. A disc without the title's data folder is refused before anything
     * is promoted. */
    PlayerStageTitleRequest missing = request;
    missing.iso_path = missing_iso_path;
    missing.disc_id = "TEST90002";
    TitleStagePaths missing_paths;
    title_stage_paths(user_data_root, missing.disc_id, &missing_paths);
    size_t missing_progress_calls = 0;
    PlayerStageCallbacks counting = { NULL, count_stage_progress, &missing_progress_calls };
    assert(run_title_stage(&missing, &counting, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) ==
           NK_ERROR_INVALID_ISO);
    assert(strstr(message, "[STAGE_DATA_FOLDER_MISSING]") != NULL);
    assert(strstr(message, "'xbdata'") != NULL);
    /* #1278: the refusal comes before the copy and names the manifest, not a
       bad disc copy, and leaves no lock file in the games folder. */
    assert(strstr(message, "title manifest") != NULL);
    assert(strstr(message, "fresh copy") == NULL);
    assert(missing_progress_calls == 0);
    assert(!nk_platform_file_exists(missing_paths.lock_path));
    assert(!nk_platform_dir_exists(missing_paths.final_root));
    assert(!nk_platform_dir_exists(missing_paths.staging_root));
    assert(summary.extracted_asset_count == 0);

    /* A data root that lives outside the disc's loose-content roots (resolved
     * from the runtime folder instead) is not demanded of the disc. */
    missing.disc_id = "TEST90004";
    missing.loose_content_roots = NULL;
    missing.loose_content_root_count = 0;
    missing.data_root = "tests/fixtures/synthetic";
    title_stage_paths(user_data_root, missing.disc_id, &missing_paths);
    assert(run_title_stage(&missing, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    title_join(path, sizeof(path), missing_paths.final_root, "EBOOT.BIN");
    assert(nk_platform_file_exists(path));

    /* 7. Cancellation leaves no game folder and no staging tree. */
    PlayerStageTitleRequest cancelled = request;
    cancelled.disc_id = "TEST90003";
    TitleStagePaths cancelled_paths;
    title_stage_paths(user_data_root, cancelled.disc_id, &cancelled_paths);
    PlayerStageCallbacks cancel = { title_cancel_always, NULL, NULL };
    assert(run_title_stage(&cancelled, &cancel, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) ==
           NK_ERROR_CANCELLED);
    assert(strstr(message, "[STAGE_CANCELLED]") != NULL);
    assert(!nk_platform_dir_exists(cancelled_paths.final_root));
    assert(!nk_platform_dir_exists(cancelled_paths.staging_root));
    assert(!nk_platform_file_exists(cancelled_paths.lock_path));

    /* 8. A disc ID that could name another directory is refused outright. */
    PlayerStageTitleRequest unsafe = request;
    unsafe.disc_id = "../TEST90001";
    assert(run_title_stage(&unsafe, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) ==
           NK_ERROR_GENERIC);
    assert(strstr(message, "[STAGE_REQUEST_INVALID]") != NULL);

    printf("[XB_TEST] Title staging transaction: promote, reuse, resume, replace, busy, refuse PASSED\n");
}

/* An archive member whose unpacked path is past the host's path limit stops the
 * copy because the data folder's path is too long, and the card says so instead
 * of blaming the disc. Run after test_title_staging_transaction, in its root. */
static void test_title_staging_names_a_long_data_folder(void) {
    static const uint8_t deep_data[] = "deep synthetic member";
    const char *deep_member =
        "deep_folder_name_padding_padding_padding_padding_a/"
        "deep_folder_name_padding_padding_padding_padding_b/"
        "deep_folder_name_padding_padding_padding_padding_c/member.bin";
    const FixtureEntry entries[] = {
        { deep_member, deep_data, sizeof(deep_data) - 1, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer xb = make_archive(entries, 1, false);
    char iso_path[NATIVE_TEST_PATH_MAX];
    char user_data_root[NATIVE_TEST_PATH_MAX];
    title_join(iso_path, sizeof(iso_path), native_test_get_root(), "deep-archive-title.iso");
    title_join(user_data_root, sizeof(user_data_root), native_test_get_root(), "user-data-deep");
    write_title_fixture_iso(iso_path, true, &xb);
    free(xb.data);

    static const char *const whole_usrdir[] = { "." };
    PlayerStageTitleRequest request;
    memset(&request, 0, sizeof(request));
    request.iso_path = iso_path;
    request.user_data_root = user_data_root;
    request.disc_id = "TEST90009";
    request.disc_version = "1.00";
    request.loose_content_roots = whole_usrdir;
    request.loose_content_root_count = 1;
    request.data_root = "xbdata";
    TitleStagePaths paths;
    title_stage_paths(user_data_root, request.disc_id, &paths);

    char unpacked[NATIVE_TEST_PATH_MAX];
    title_join(unpacked, sizeof(unpacked), paths.staging_root, "xbdata/assets.xb.d");
    title_join(unpacked, sizeof(unpacked), unpacked, deep_member);
    bool past_limit = nk_platform_path_exceeds_limit(unpacked, false);

    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    NkResult result = run_title_stage(&request, NULL, &summary, &outcome, prepared_root,
                                      sizeof(prepared_root), message, sizeof(message));
#if defined(_WIN32) || defined(_WIN64)
    /* The fixture is deep enough for Windows' 260-character limit from any
       temporary folder; a process with long paths enabled has no such limit. */
    assert(past_limit || result == NK_OK);
#endif
    if (past_limit) {
        assert(result == NK_ERROR_PATH_TOO_LONG);
        assert(strstr(message, "[STAGE_PATH_TOO_LONG]") != NULL);
        assert(strstr(message, "data folder is too long") != NULL);
        assert(strstr(message, "Nothing is wrong with the disc") != NULL);
        assert(strstr(message, "damaged") == NULL);
        assert(strstr(message, "longer than this system allows") != NULL);
        assert(!nk_platform_dir_exists(paths.final_root));
        assert(!nk_platform_dir_exists(paths.staging_root));
    } else {
        /* This host's path limit is not reached, so only the successful stage is checked;
           the [STAGE_PATH_TOO_LONG] report did not run here. */
        assert(result == NK_OK);
        printf("[XB_TEST] A too-long data folder path is named, not blamed on the disc SKIP "
               "(this host's path limit is not reached; the staged copy succeeded)\n");
        g_skipped_cases++;
        return;
    }
    printf("[XB_TEST] A too-long data folder path is named, not blamed on the disc PASSED\n");
}

/* A title request in its own data root, staged from a fresh archive-layout disc. */
typedef struct {
    char iso_path[NATIVE_TEST_PATH_MAX];
    char user_data_root[NATIVE_TEST_PATH_MAX];
    PlayerStageTitleRequest request;
    TitleStagePaths paths;
} TitleStageFixture;

static void title_stage_fixture(TitleStageFixture *fixture, const char *disc_id) {
    static const uint8_t raw_data[] = "staged native XB data";
    static const char *const whole_usrdir[] = { "." };
    const FixtureEntry entries[] = {
        { "data/raw.bin", raw_data, sizeof(raw_data) - 1, NK_XB_COMPRESSION_NONE }
    };
    char name[96];
    memset(fixture, 0, sizeof(*fixture));
    ByteBuffer xb = make_archive(entries, 1, false);
    snprintf(name, sizeof(name), "%s.iso", disc_id);
    title_join(fixture->iso_path, sizeof(fixture->iso_path), native_test_get_root(), name);
    snprintf(name, sizeof(name), "user-data-%s", disc_id);
    title_join(fixture->user_data_root, sizeof(fixture->user_data_root),
               native_test_get_root(), name);
    write_title_fixture_iso(fixture->iso_path, true, &xb);
    free(xb.data);
    fixture->request.iso_path = fixture->iso_path;
    fixture->request.user_data_root = fixture->user_data_root;
    fixture->request.disc_id = disc_id;
    fixture->request.disc_version = "1.00";
    fixture->request.loose_content_roots = whole_usrdir;
    fixture->request.loose_content_root_count = 1;
    fixture->request.data_root = "xbdata";
    title_stage_paths(fixture->user_data_root, disc_id, &fixture->paths);
}

/* The support-PRX copy from the user's PPSSPP dump folder is optional: a
 * module that cannot be copied (here an empty libfont.prx, as an interrupted
 * dump leaves) is left out and the title is still set up. Run after
 * test_title_staging_transaction, whose root is APPDATA and HOME. */
static void test_title_staging_skips_a_broken_support_prx(void) {
    TitleStageFixture fixture;
    title_stage_fixture(&fixture, "TEST90011");
    char dump[NATIVE_TEST_PATH_MAX];
    char empty_prx[NATIVE_TEST_PATH_MAX];
    char good_prx[NATIVE_TEST_PATH_MAX];
    char path[NATIVE_TEST_PATH_MAX];
    title_join(dump, sizeof(dump), native_test_get_root(), "PPSSPP/PSP/SYSTEM/DUMP");
    assert(nk_platform_mkdir_p(dump));
    title_join(empty_prx, sizeof(empty_prx), dump, "libfont.prx");
    title_join(good_prx, sizeof(good_prx), dump, "scePsmf_library.prx");
    write_file_bytes(empty_prx, "", 0);
    write_file_bytes(good_prx, "synthetic psmf", 14);

    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    NkResult result = run_title_stage(&fixture.request, NULL, &summary, &outcome,
                                      prepared_root, sizeof(prepared_root),
                                      message, sizeof(message));
    remove(empty_prx);
    remove(good_prx);
    assert(result == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    title_join(path, sizeof(path), fixture.paths.final_root, "EXTRACTED/decrypted/libfont.prx");
    assert(!nk_platform_file_exists(path));
    title_join(path, sizeof(path), fixture.paths.final_root,
               "EXTRACTED/decrypted/scePsmf_library.prx");
    assert(nk_platform_file_exists(path));
    printf("[XB_TEST] A support PRX that cannot be copied is left out, not fatal PASSED\n");
}

/* A leftover that cannot be removed yet (a program still holds a file in it)
 * does not stop a title whose complete, matching tree is already in place. */
static void test_title_staging_reuses_past_a_stuck_leftover(void) {
    TitleStageFixture fixture;
    title_stage_fixture(&fixture, "TEST90012");
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    char path[NATIVE_TEST_PATH_MAX];
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);

#if defined(_WIN32) || defined(_WIN64)
    assert(nk_platform_mkdir_p(fixture.paths.retired_root));
    title_join(path, sizeof(path), fixture.paths.retired_root, "held.bin");
    write_file_bytes(path, "held", 4);
    /* No delete sharing: nothing can remove the file while this is open. */
    HANDLE holder = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(holder != INVALID_HANDLE_VALUE);
#else
    title_join(path, sizeof(path), fixture.paths.retired_root, "held");
    assert(nk_platform_mkdir_p(path));
    char held_file[NATIVE_TEST_PATH_MAX];
    title_join(held_file, sizeof(held_file), path, "held.bin");
    write_file_bytes(held_file, "held", 4);
    /* Setup can't compare a folder nobody may list. The mode is changed and
     * restored on one descriptor, which stays valid when the folder moves. */
    int held_fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    assert(held_fd >= 0);
    assert(fchmod(held_fd, 0) == 0);
#endif
    NkResult result = run_title_stage(&fixture.request, NULL, &summary, &outcome,
                                      prepared_root, sizeof(prepared_root),
                                      message, sizeof(message));
    bool leftover_kept = nk_platform_dir_exists(fixture.paths.retired_root);
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(holder);
    assert(leftover_kept);
#else
    /* The folder itself can move, so it is put aside with its file (#6396).
     * A superuser can list it and finds a file that the new tree lacks. */
    assert(fchmod(held_fd, 0700) == 0);
    assert(close(held_fd) == 0);
    char aside[sizeof(fixture.paths.final_root) + 32];
    snprintf(aside, sizeof(aside), "%s.kept-1/held/held.bin", fixture.paths.final_root);
    assert(!leftover_kept && nk_platform_get_file_size(aside) == 4);
#endif
    assert(result == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(strcmp(prepared_root, fixture.paths.final_root) == 0);

    /* Once nothing holds it, the next staging of the title clears it. */
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(!nk_platform_dir_exists(fixture.paths.retired_root));
    printf("[XB_TEST] A stuck leftover does not block a matching staged tree PASSED\n");
}

#if defined(_WIN32) || defined(_WIN64)
static DWORD WINAPI stage_let_go(void *handle) {
    Sleep(400);
    return CloseHandle((HANDLE)handle) ? 0u : 1u;
}

/* #5571: a scanner holds a file of the old tree for a moment while the new one is finished. */
static void test_player_stage_title_waits_for_a_held_file(void) {
    TitleStageFixture fixture;
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH], message[1024], path[NATIVE_TEST_PATH_MAX];
    title_stage_fixture(&fixture, "TEST90019");
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    fixture.request.disc_version = "1.02";
    title_join(path, sizeof(path), fixture.paths.final_root, "EBOOT.BIN");
    HANDLE holder = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    assert(holder != INVALID_HANDLE_VALUE);
    HANDLE thread = CreateThread(NULL, 0, stage_let_go, holder, 0, NULL);
    assert(thread != NULL);
    NkResult result = run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                                      sizeof(prepared_root), message, sizeof(message));
    assert(WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0 && CloseHandle(thread));
    if (result != NK_OK) fprintf(stderr, "[XB_TEST] held file: %s\n", message);
    assert(result == NK_OK && outcome == PLAYER_STAGE_TITLE_STAGED);
    printf("[XB_TEST] A file held for a moment does not discard the copied files PASSED\n");
}
#endif

/* Replacing a tree takes two renames. An interruption between them leaves no
 * games/<disc>: the previous tree in .retired and, when the new one was
 * complete, the new tree with its staging record in .staging. The next staging
 * puts one of them back in place instead of discarding both. */
static void test_title_staging_recovers_an_interrupted_promotion(void) {
    TitleStageFixture fixture;
    title_stage_fixture(&fixture, "TEST90013");
    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    char path[NATIVE_TEST_PATH_MAX];
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);

    /* Only the previous tree survived, under .retired: it comes back. */
    title_join(path, sizeof(path), fixture.paths.final_root, "previous-marker.bin");
    write_file_bytes(path, "previous", 8);
    assert(rename(fixture.paths.final_root, fixture.paths.retired_root) == 0);
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(nk_platform_file_exists(path));
    assert(!nk_platform_dir_exists(fixture.paths.retired_root));
    assert(!nk_platform_dir_exists(fixture.paths.staging_root));

    /* The new complete tree waits under .staging and the previous one under
     * .retired: the new one is promoted and the previous one removed. */
    remove(path);
    title_join(path, sizeof(path), fixture.paths.final_root, "new-marker.bin");
    write_file_bytes(path, "new", 3);
    assert(rename(fixture.paths.final_root, fixture.paths.staging_root) == 0);
    char older[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_mkdir_p(fixture.paths.retired_root));
    title_join(older, sizeof(older), fixture.paths.retired_root, "EBOOT.BIN");
    write_file_bytes(older, "OLD!", 4);
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_REUSED);
    assert(nk_platform_file_exists(path));
    assert(summary.extracted_asset_count == 1);
    assert(!nk_platform_dir_exists(fixture.paths.retired_root));
    assert(!nk_platform_dir_exists(fixture.paths.staging_root));
    printf("[XB_TEST] An interrupted promotion is recovered, not discarded PASSED\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* A disc image path that names a Windows device is refused by name before setup looks it up,
 * makes a folder or opens it (#3337). The device-namespace spellings name the fixture's own
 * image, which Windows opens as that file, so a missing refusal sets the game up instead. */
static void test_title_staging_refuses_device_paths(void) {
    TitleStageFixture fixture;
    title_stage_fixture(&fixture, "TEST90021");
    char absolute_iso[NATIVE_TEST_PATH_MAX];
    assert(nk_platform_absolute_path(fixture.iso_path, absolute_iso, sizeof(absolute_iso)));
    static const char *const prefixes[] = { "\\\\.\\", "\\??\\", "\\\\?\\GLOBALROOT\\??\\" };
    char device_isos[4][NATIVE_TEST_PATH_MAX + 32];
    for (size_t i = 0; i < 3u; i++) {
        int written = snprintf(device_isos[i], sizeof(device_isos[i]), "%s%s", prefixes[i],
                               absolute_iso);
        assert(written > 0 && (size_t)written < sizeof(device_isos[i]));
    }
    title_join(device_isos[3], sizeof(device_isos[3]), native_test_get_root(), "NUL");

    PlayerStageSummary summary;
    PlayerStageTitleOutcome outcome;
    char prepared_root[NK_MAX_PATH];
    char message[1024];
    char stage_root[NATIVE_TEST_PATH_MAX];
    for (size_t i = 0; i < 4u; i++) {
        fixture.request.iso_path = device_isos[i];
        assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                               sizeof(prepared_root), message, sizeof(message)) ==
               NK_ERROR_INVALID_ISO);
        assert(strstr(message, "[DISC_PATH_IS_DEVICE]") != NULL);
        assert(!nk_platform_dir_exists(fixture.paths.games_root));

        title_join(stage_root, sizeof(stage_root), native_test_get_root(), "device-stage");
        assert(player_stage_game_with_summary(device_isos[i], stage_root, NULL, 0, NULL,
                                              &summary, message, sizeof(message)) ==
               NK_ERROR_INVALID_ISO);
        assert(strstr(message, "[DISC_PATH_IS_DEVICE]") != NULL);
        assert(!nk_platform_dir_exists(stage_root));
    }

    /* The image's own path sets the game up. */
    fixture.request.iso_path = fixture.iso_path;
    assert(run_title_stage(&fixture.request, NULL, &summary, &outcome, prepared_root,
                           sizeof(prepared_root), message, sizeof(message)) == NK_OK);
    assert(outcome == PLAYER_STAGE_TITLE_STAGED);
    printf("[XB_TEST] A disc image path naming a Windows device is refused by name PASSED\n");
}
#endif

/* nk_xb_unpack writes a file-backed archive's members under one destination
 * tree: nested member folders are made, each member holds its own bytes, and
 * the progress callback sees one call per written member carrying the
 * completed and total counts. A callback that answers false stops the loop
 * with NK_ERROR_CANCELLED, leaving the members it had not reached unwritten. */
typedef struct {
    size_t call_count;
    size_t stop_at;
    size_t last_completed;
    size_t last_total;
} UnpackProgressState;

static bool unpack_progress_cb(const NkXbEntry *entry, size_t completed,
                               size_t total, void *userdata) {
    assert(entry != NULL);
    UnpackProgressState *state = (UnpackProgressState *)userdata;
    assert(state != NULL);
    state->call_count++;
    state->last_completed = completed;
    state->last_total = total;
    assert(completed >= 1u && completed <= total);
    if (state->stop_at > 0u && state->call_count >= state->stop_at) return false;
    return true;
}

static void test_nk_xb_unpack(void) {
    printf("[XB_TEST] Testing nk_xb_unpack on a two-member archive...\n");
    static const uint8_t first_data[] = "unpack member 1 content";
    static const uint8_t second_data[] = "unpack member 2 content in subfolder";
    const FixtureEntry entries[] = {
        { "file1.txt", first_data, sizeof(first_data) - 1u, NK_XB_COMPRESSION_NONE },
        { "sub/file2.txt", second_data, sizeof(second_data) - 1u, NK_XB_COMPRESSION_NONE }
    };
    ByteBuffer archive_bytes = make_archive(entries, sizeof(entries) / sizeof(entries[0]), false);
    const char *archive_path = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack.xb";
    const char *dest_root = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_out";
    const char *cancel_root = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_cancel";
    write_file_bytes(archive_path, archive_bytes.data, archive_bytes.size);
    free(archive_bytes.data);

    char error[256];
    error[0] = '\0';

    /* A missing archive or destination is refused; the empty destination string
     * is not silently read as the process working directory. */
    assert(nk_xb_unpack(NULL, dest_root, NULL, NULL, error, sizeof(error)) != NK_OK);
    assert(nk_xb_unpack(archive_path, NULL, NULL, NULL, error, sizeof(error)) != NK_OK);
    assert(nk_xb_unpack(archive_path, "", NULL, NULL, error, sizeof(error)) != NK_OK);
    assert(nk_xb_unpack(SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_missing.xb", dest_root,
                        NULL, NULL, error, sizeof(error)) != NK_OK);

    /* Both members, one nested, each with exactly its own bytes. */
    assert(native_test_remove_tree(dest_root));
    UnpackProgressState progress = { 0u, 0u, 0u, 0u };
    assert(nk_xb_unpack(archive_path, dest_root, unpack_progress_cb, &progress,
                        error, sizeof(error)) == NK_OK);
    assert(progress.call_count == 2u);
    assert(progress.last_completed == 2u && progress.last_total == 2u);

    const char *first_path = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_out/file1.txt";
    const char *second_path = SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_out/sub/file2.txt";
    assert(nk_platform_file_exists(first_path));
    assert(nk_platform_file_exists(second_path));

    uint8_t read_back[128];
    FILE *handle = fopen(first_path, "rb");
    assert(handle != NULL);
    size_t read_size = fread(read_back, 1, sizeof(read_back), handle);
    assert(fclose(handle) == 0);
    assert(read_size == sizeof(first_data) - 1u);
    assert(memcmp(read_back, first_data, read_size) == 0);

    handle = fopen(second_path, "rb");
    assert(handle != NULL);
    read_size = fread(read_back, 1, sizeof(read_back), handle);
    assert(fclose(handle) == 0);
    assert(read_size == sizeof(second_data) - 1u);
    assert(memcmp(read_back, second_data, read_size) == 0);

    /* Answering false after the first member stops the loop there: the second
     * member is never written, so the cancellation is not just a return code. */
    assert(native_test_remove_tree(cancel_root));
    UnpackProgressState cancelled = { 0u, 1u, 0u, 0u };
    assert(nk_xb_unpack(archive_path, cancel_root, unpack_progress_cb, &cancelled,
                        error, sizeof(error)) == NK_ERROR_CANCELLED);
    assert(cancelled.call_count == 1u);
    assert(nk_platform_file_exists(SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_cancel/file1.txt"));
    assert(!nk_platform_file_exists(SR_SELFTEST_BUILD_ROOT "/test_xb_unpack_cancel/sub/file2.txt"));

    /* #3422: a destination that already exists is refused before anything is written. A file
     * already there keeps its bytes, and no other member is added beside it. The folder may
     * be one the disc staged, or one an earlier unpack filled. */
    assert(native_test_remove_tree(dest_root));
    assert(nk_platform_mkdir_p(dest_root));
    static const uint8_t earlier_data[] = "earlier";
    write_file_bytes(first_path, earlier_data, sizeof(earlier_data) - 1u);
    error[0] = '\0';
    assert(nk_xb_unpack(archive_path, dest_root, NULL, NULL, error, sizeof(error)) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(strstr(error, "test_xb_unpack_out") != NULL);
    handle = fopen(first_path, "rb");
    assert(handle != NULL);
    read_size = fread(read_back, 1, sizeof(read_back), handle);
    assert(fclose(handle) == 0);
    assert(read_size == sizeof(earlier_data) - 1u);
    assert(memcmp(read_back, earlier_data, read_size) == 0);
    assert(!nk_platform_file_exists(second_path));
    /* An empty existing folder, and a file at the destination's name, are refused too. */
    assert(native_test_remove_tree(dest_root));
    assert(nk_platform_mkdir_p(dest_root));
    assert(nk_xb_unpack(archive_path, dest_root, NULL, NULL, error, sizeof(error)) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(!nk_platform_file_exists(first_path));
    assert(native_test_remove_tree(dest_root));
    write_file_bytes(dest_root, earlier_data, sizeof(earlier_data) - 1u);
    assert(nk_xb_unpack(archive_path, dest_root, NULL, NULL, error, sizeof(error)) ==
           NK_ERROR_ALREADY_EXISTS);
    assert(nk_platform_file_exists(dest_root) && !nk_platform_dir_exists(dest_root));
    assert(remove(dest_root) == 0);

    assert(native_test_remove_tree(dest_root));
    assert(native_test_remove_tree(cancel_root));
    assert(remove(archive_path) == 0);
    printf("[XB_TEST] nk_xb_unpack tests PASSED\n");
}

int main(void) {
    printf("[XB_TEST] Starting native clean-room XB parser tests...\n");
    test_roundtrip_all_compression_modes();
    test_file_backed_archive_is_lazy();
    test_lazy_mount_size_checks();
    test_file_backed_duplicate_validation();
    test_lazy_payload_failure_is_deferred();
    test_stored_entry_shorter_than_expanded_size();
    test_huffman_final_buffered_bits();
    test_big_endian_fields();
    test_truncated_header();
    test_path_traversal();
    test_corrupt_huffman_prefix();
    test_truncated_huffman_body();
    test_lzs_lookback_floor();
    test_expansion_limit();
    test_compressed_header_expansion_limit();
    test_duplicate_canonical_path();
    test_lazy_read_checks_compressed_header();
    test_lazy_mount_retail_string_table_at_eof();
    test_unpack_refuses_host_aliased_names();
    test_unpack_refuses_case_collisions();
    test_unpack_keeps_identical_case_pairs();
    test_unpack_case_pair_read_error_writes_nothing();
    test_unpack_case_pair_message_names_both();
    test_unpack_refuses_windows_name_aliases();
    test_unpack_sjis_trail_backslash_is_not_a_separator();
    test_deterministic_mutation_fuzz();
    test_archive_vfs_precedence();
    test_archive_vfs_sjis_kana_pairs_stay_distinct();
    test_archive_vfs_sjis_trail_5c_member();
    test_archive_vfs_duplicate_unqualified_member_first_mount_wins();
    test_archive_vfs_oversize_member_decoded_once();
    test_archive_vfs_provider();
    test_archive_vfs_many_members();
    test_archive_vfs_mount_scaling();
    test_archive_vfs_keeps_one_open_handle();
    test_staging_cleanup_boundary();
    test_staging_discard_with_a_shared_open_file();
    test_staging_discard_with_read_only_entries();
    test_staging_discard_reparse_boundary();
    test_iso_to_native_staging_pipeline();
    test_staging_unpacks_every_xb_variant();
    test_staging_refuses_xb_folder_collision();
    test_title_staging_transaction();
    test_title_staging_names_a_long_data_folder();
    test_title_staging_skips_a_broken_support_prx();
    test_title_staging_reuses_past_a_stuck_leftover();
#if defined(_WIN32) || defined(_WIN64)
    test_player_stage_title_waits_for_a_held_file();
#endif
    test_title_staging_recovers_an_interrupted_promotion();
#if defined(_WIN32) || defined(_WIN64)
    test_title_staging_refuses_device_paths();
#endif
    test_nk_xb_unpack();
    if (g_skipped_cases != 0u) {
        printf("[XB_TEST] NATIVE XB PARSER TESTS PASSED WITH %u SKIP (see the SKIP lines above)\n",
               g_skipped_cases);
        return 0;
    }
    printf("[XB_TEST] ALL NATIVE XB PARSER TESTS PASSED\n");
    return 0;
}
