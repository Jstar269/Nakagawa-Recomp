/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2013- PPSSPP Project (PBPReader.h)
 * Copyright (c) 2026- PPSSPP Project (PSARUnpack.cpp)
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * Experimental, explicit font import only. Format and block transformations
 * derived from PPSSPP 22ceb12c0afa96a801a48feb4f9f69bcbb986d19
 * (docs/PsarFileFormat.md, Core/Util/PSARUnpack.cpp, Core/ELF/PBPReader.h
 * and Core/ELF/PrxDecrypter.cpp, GPL-2.0-or-later). Modified for bounded
 * direct-name records and staged font installation. See PROVENANCE.md.
 */
#include "nk_psp_psar_fonts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_font.h"
#include "nk_platform.h"
#include "nk_psp_aes.h"
#include "nk_psp_builtin_keys.h"
#include "nk_psp_container.h"
#include "nk_psp_inflate.h"
#include "nk_psp_kirk.h"
#include "nk_psp_prx.h"
#include "nk_shared_helpers.h"
#include "nk_types.h"

enum { DESCRIPTION = 0x110, OVERHEAD = 0x150 };

static const char *const font_names[NK_FONT_PSP_FONT_COUNT] = {
    "jpn0.pgf", "kr0.pgf", "ltn0.pgf", "ltn1.pgf", "ltn2.pgf", "ltn3.pgf",
    "ltn4.pgf", "ltn5.pgf", "ltn6.pgf", "ltn7.pgf", "ltn8.pgf", "ltn9.pgf",
    "ltn10.pgf", "ltn11.pgf", "ltn12.pgf", "ltn13.pgf", "ltn14.pgf", "ltn15.pgf"
};

typedef struct {
    uint8_t *bytes;
    size_t size;
} FontData;

typedef struct {
    FILE *file;
    uint64_t pos, end;
    bool disc; /* the input is a disc image, not a loose updater file */
    bool encrypted;
    NkPspCtx ctx;
    NkKeystore *keys;
    uint8_t expanded[144];
    NkPsarFontResult *result;
} Archive;

static bool refuse(NkPsarFontResult *result, const char *status, const char *message) {
    result->count = 0;
    result->status = status;
    snprintf(result->message, sizeof(result->message), "%s", message);
    return false;
}

/* The refusals for an updater's version, for a disc image or a loose updater file: %s is a
 * newer version the updater names; the other two are for a version or archive revision that
 * can't be read. */
#define DISC_TOO_NEW \
    "This disc's updater (version %s) is too new to get fonts from. Try a disc with version " \
    NK_PSAR_FONT_LAST_VERSION " or older."
#define DISC_UNREADABLE \
    "Nakagawa can't get fonts from this disc's updater. Try a disc with version " \
    NK_PSAR_FONT_LAST_VERSION " or older."
#define FILE_TOO_NEW \
    "This updater (version %s) is too new to get fonts from. Try version " \
    NK_PSAR_FONT_LAST_VERSION " or older."
#define FILE_UNREADABLE \
    "Nakagawa can't get fonts from this updater. Try version " NK_PSAR_FONT_LAST_VERSION " or older."

/* `version` is a checked "N.NN", or NULL when the updater names none that can be read. */
static bool refuse_version(Archive *a, const char *version) {
    char text[sizeof(a->result->message)];
    if (version)
        snprintf(text, sizeof(text), a->disc ? DISC_TOO_NEW : FILE_TOO_NEW, version);
    else
        snprintf(text, sizeof(text), "%s", a->disc ? DISC_UNREADABLE : FILE_UNREADABLE);
    return refuse(a->result, "PSAR_FONT_VERSION", text);
}

static bool malformed(Archive *a) {
    return refuse(a->result, "PSAR_FONT_FORMAT", "The updater is incomplete or malformed");
}

static bool decode_failed(Archive *a) {
    return refuse(a->result, "PSAR_FONT_DECODE", "Could not decode the updater's font records");
}

static bool read_failed(Archive *a) {
    return refuse(a->result, "PSAR_FONT_READ_FAILED", "Could not read the disc or updater");
}

static int read_at(void *file, uint64_t offset, void *buf, size_t len) {
#ifdef NK_PSAR_FONT_TEST
    const char *range = getenv("NK_PSAR_FORBID_READ");
    unsigned long long begin, end;
    if (range && sscanf(range, "%llu:%llu", &begin, &end) == 2 &&
        offset < end && offset + len > begin) _Exit(85);
    range = getenv("NK_PSAR_FAIL_READ");
    if (range && sscanf(range, "%llu:%llu", &begin, &end) == 2 &&
        offset < end && offset + len > begin) return -1;
#endif
    return nk_fseek64(file, (int64_t)offset, SEEK_SET) == 0 &&
           fread(buf, 1, len, file) == len ? 0 : -1;
}

/* NULL means skip. In particular no fread, prefetch, copy or CBC lookahead. */
static bool take(Archive *a, void *out, size_t length) {
    if (a->pos > a->end || length > a->end - a->pos) return malformed(a);
    if (out && read_at(a->file, a->pos, out, length) != 0) return read_failed(a);
    a->pos += length;
    return true;
}

static bool locate(Archive *a, bool disc) {
    uint8_t pbp[40];
    if (disc) {
        NkPsarSource image = {read_at, a->file, a->end};
        uint32_t size;
        int found = 0;
        int rc = nk_disc_updater_extent(&a->ctx, &image, &found, &a->pos, &size);
        if (rc == NK_PSP_ERR_INPUT) return read_failed(a);
        if (rc != NK_PSP_OK) return malformed(a);
        if (!found)
            return refuse(a->result, "PSAR_FONT_NO_UPDATER", "No readable updater on this disc");
        a->end = a->pos + size;
    }
    uint64_t start = a->pos;
    if (!take(a, pbp, 4)) return false;
    if (disc && !memcmp(pbp, "PSAR", 4)) {
        a->pos = start;
        return true;
    }
    if (memcmp(pbp, "\0PBP", 4)) return malformed(a);
    if (!take(a, pbp + 4, sizeof(pbp) - 4)) return false;
    if (nk_read_le32(pbp + 4) != 0x00010001u)
        return refuse(a->result, "PSAR_FONT_VERSION", "Unsupported updater package version");
    uint32_t previous = sizeof(pbp);
    for (unsigned i = 8; i < sizeof(pbp); i += 4) {
        uint32_t offset = nk_read_le32(pbp + i);
        if (offset < previous || offset > a->end - start) return malformed(a);
        previous = offset;
    }
    a->pos = start + previous;
    return true;
}

/* The block's own metadata determines the second record's padded size.
 * For descriptions and contents also require the enclosing extent to agree.
 * Never probe another candidate length or borrow bytes from the next block. */
static bool block(Archive *a, uint32_t extent, uint16_t index_size,
                  uint8_t **out, uint32_t *length) {
    uint8_t header[OVERHEAD];
    uint32_t size = extent;
    if (a->encrypted) {
        if (extent && (extent <= OVERHEAD || extent > a->end - a->pos)) return malformed(a);
        if (!take(a, header, OVERHEAD)) return false;
        AES_ctx aes;
        AES_set_key(&aes, nk_psar_demangle_key(), 128);
        AES_cbc_decrypt(&aes, header + 0x20, header + 0x20, OVERHEAD - 0x20);
        nk_secure_zero(&aes, sizeof(aes));
        if (nk_read_le32(header + 0xd0) != 0x0e000000u) return decode_failed(a);
        size = nk_read_le32(header + 0xb0);
        if (!size || size > NK_FONT_PGF_MAX_BYTES || nk_read_le32(header + 0xb4) != 0x80)
            return malformed(a);
        uint32_t wire = OVERHEAD + ((size + 15u) & ~15u);
        if (extent ? wire != extent : (size != 100 && size != 144 && size != index_size))
            return malformed(a);
        extent = wire;
    }
    uint32_t prefix = a->encrypted ? OVERHEAD : 0;
    if (!size || extent < prefix || extent - prefix > a->end - a->pos) return malformed(a);
    uint8_t *data = malloc(extent);
    if (!data) return refuse(a->result, "PSAR_FONT_MEMORY", "Not enough memory for the fonts");
    if (!take(a, data + prefix, extent - prefix)) {
        free(data);
        return false;
    }
    if (a->encrypted) {
        memcpy(data, header, OVERHEAD);
        if (nk_prx_decode_block(&a->ctx, data, extent, a->expanded, 0x51) != (int)size) {
            free(data);
            return decode_failed(a);
        }
    }
    *out = data;
    *length = size;
    return true;
}

static bool description(Archive *a, uint8_t desc[DESCRIPTION]) {
    uint8_t *data;
    uint32_t size;
    if (!block(a, DESCRIPTION + (a->encrypted ? OVERHEAD : 0), 0, &data, &size)) return false;
    if (size == DESCRIPTION) memcpy(desc, data, size);
    free(data);
    return size == DESCRIPTION || malformed(a);
}

/* The direct-name era in the reference format is the outer limit. The
 * actual descriptions must still be direct even inside that range. */
static bool read_index(Archive *a, char version[5]) {
    uint8_t header[16], marker[4], first[DESCRIPTION];
    uint64_t start = a->pos;
    if (!take(a, header, sizeof(header))) return false;
    if (memcmp(header, "PSAR", 4)) return malformed(a);
    if (header[4] != 2 && header[4] != 3)
        return refuse_version(a, NULL);
    uint32_t total = nk_read_le32(header + 8);
    if (total < sizeof(header) + DESCRIPTION || total > a->end - start) return malformed(a);
    uint64_t padding = a->end - start - total;
    if (padding != 0 && padding != 16 && padding != 32) return malformed(a);
    a->end = start + total;
    if (read_at(a->file, a->pos + 16, marker, sizeof(marker))) return read_failed(a);
    a->encrypted = memcmp(marker, "333,", 4) != 0;
    if (a->encrypted) {
        NkKeystore *ks = nk_keystore_create();
        char err[128];
        if (!ks || nk_keystore_load_builtin(ks, err, sizeof(err)) != NK_PSP_OK) {
            nk_keystore_free(ks);
            return decode_failed(a);
        }
        a->keys = ks;
        nk_psp_ctx_init(&a->ctx, ks);
        if (kirk7(&a->ctx, a->expanded, nk_psar_updater_key(), sizeof(a->expanded), 0x51))
            return decode_failed(a);
    }
    if (!description(a, first)) return false;
    const char *text = (const char *)first + 0x10;
    const char *end = memchr(text, 0, 0x80);
    const char *v = end ? strrchr(text, ',') : NULL;
    if (v) ++v;
    if (!v || end - v != 4 || v[1] != '.' || v[0] < '1' || v[0] > '9' ||
        v[2] < '0' || v[2] > '9' || v[3] < '0' || v[3] > '9')
        return refuse_version(a, NULL);
    if (strcmp(v, NK_PSAR_FONT_LAST_VERSION) > 0) return refuse_version(a, v);
    memcpy(version, v, 5);
    uint32_t size = nk_read_le32(first + 0x90);
    if (!a->encrypted) {
        if (size == 0 || size > UINT16_MAX) return malformed(a);
        return take(a, NULL, size);
    }
    uint8_t *second;
    if (!block(a, 0, nk_read_le16(first + 0x90), &second, &size)) return false;
    free(second);
    return true;
}

/* Require exactly one complete RFC 1950 stream. The general inflater also
 * accepts raw DEFLATE and trailing data, which aren't PSAR font encodings. */
static bool inflate_font(const uint8_t *src, size_t n, size_t expected, FontData *font) {
    if (n < 6 || src[0] != 0x78 || (src[1] & 0x20) ||
        (src[0] * 256u + src[1]) % 31u) return false;
    font->bytes = malloc(expected);
    size_t consumed = 0;
    if (!font->bytes ||
        nk_psp_inflate_raw_into(src + 2, n - 6, font->bytes, expected, &font->size,
                                &consumed, NULL, 0) != NK_INFLATE_OK ||
        consumed != n - 6 || font->size != expected) return false;
    uint32_t lo = 1, hi = 0;
    for (size_t i = 0; i < expected; ++i) {
        lo = (lo + font->bytes[i]) % 65521;
        hi = (hi + lo) % 65521;
    }
    return src[n - 4] == hi >> 8 && src[n - 3] == (hi & 255) &&
           src[n - 2] == lo >> 8 && src[n - 1] == (lo & 255);
}

static bool bad_name(Archive *a) {
    return refuse(a->result, "PSAR_FONT_NAME", "Invalid or duplicate updater font name");
}

static bool identify(Archive *a, const uint8_t *desc, int *index) {
    const char *name = (const char *)desc + 4;
    const char *end = memchr(name, 0, 0xfc);
    *index = -1;
    if (!end || end == name || strchr(name, '\\') || strstr(name, "..") ||
        strstr(name, "//") || strstr(name, "/./")) return bad_name(a);
    for (const char *p = end; p < name + 0xfc; ++p)
        if (*p) return bad_name(a);

    /* The index must identify each payload without probing a candidate file
     * list. Never use an archive name, even an accepted one, as a host path. */
    static const char prefix[] = "flash0:/font/";
    if (!strncmp(name, prefix, sizeof(prefix) - 1)) {
        const char *leaf = name + sizeof(prefix) - 1;
        for (int i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
            if (!strcmp(leaf, font_names[i])) {
                *index = i;
                return true;
            }
        }
        if (strchr(leaf, '/') || !strncmp(leaf, "ltn", 3) ||
            !strncmp(leaf, "jpn0", 4) || !strncmp(leaf, "kr0", 3)) return bad_name(a);
    }
    char lower[0xfc];
    for (size_t i = 0; i <= (size_t)(end - name); ++i) {
        char c = name[i];
        lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 'a' - 'A') : c;
    }
    if (strstr(lower, ".pgf") && (strstr(lower, "ltn") || strstr(lower, "jpn0") ||
        strstr(lower, "kr0"))) return bad_name(a);
    if (strncmp(name, "flash0:/", 8) && strncmp(name, "flash1:/", 8) &&
        strncmp(name, "ipl:/", 5))
        return refuse(a->result, "PSAR_FONT_LAYOUT", "This updater does not list files by path");
    return true;
}

static bool walk(Archive *a, FontData fonts[NK_FONT_PSP_FONT_COUNT]) {
    while (a->pos < a->end) {
        uint8_t desc[DESCRIPTION];
        int index;
        if (!description(a, desc)) return false;
        if (nk_read_le32(desc + 0x100)) return malformed(a);
        if (!identify(a, desc, &index)) return false;
        uint32_t extent = nk_read_le32(desc + 0x104);
        if (index < 0) {
            if (!take(a, NULL, extent)) return false;
            continue;
        }
        if (fonts[index].bytes) return bad_name(a);
        uint32_t expanded = nk_read_le32(desc + 0x108);
        /* The decoded payload cap excludes the encrypted header and padding. */
        uint32_t max_extent = a->encrypted ? OVERHEAD + ((NK_FONT_PGF_MAX_BYTES + 15u) & ~15u)
                                           : NK_FONT_PGF_MAX_BYTES;
        if (!extent || !expanded || extent > max_extent ||
            expanded > NK_FONT_PGF_MAX_BYTES || extent > a->end - a->pos) return malformed(a);
        uint8_t *compressed;
        uint32_t size;
        if (!block(a, extent, 0, &compressed, &size)) return false;
        bool ok = inflate_font(compressed, size, expanded, &fonts[index]);
        free(compressed);
        if (!ok) return decode_failed(a);
    }
    return true;
}

/* A write is made only through fixed path components in the resolved data root.
 * The archive's version component has already been checked by the parser. */
static bool install_path(char out[NK_MAX_PATH], const char *parent, const char *name) {
    size_t len = strlen(parent);
    char sep = nk_platform_path_separator();
    bool joined = len != 0 && parent[len - 1] == sep;
    char separator[2] = {sep, 0};
    int n = snprintf(out, NK_MAX_PATH, "%s%s%s", parent, joined ? "" : separator, name);
    return n > 0 && n < NK_MAX_PATH;
}

static NkEntryKind install_entry(const char *path) {
    uint64_t size;
    return nk_platform_inspect_entry(path, &size);
}

static bool install_directory(const char *path) {
    NkEntryKind kind = install_entry(path);
    return kind == NK_ENTRY_DIRECTORY ||
           (kind == NK_ENTRY_MISSING && nk_platform_mkdir_p_private(path) &&
            install_entry(path) == NK_ENTRY_DIRECTORY);
}

static bool install_write(const char *path, const void *bytes, size_t size) {
    FILE *f = nk_platform_fopen_private(path, "wbx");
    if (!f) return false;
    bool ok = fwrite(bytes, 1, size, f) == size && nk_platform_sync_file(f);
    return fclose(f) == 0 && ok;
}

static bool install_same_font(const char *path, const FontData *data) {
    uint64_t size = 0;
    if (nk_platform_inspect_entry(path, &size) != NK_ENTRY_FILE || size != data->size) return false;
    FILE *f = nk_platform_open_regular_file(path);
    if (!f) return false;
    uint8_t buf[8192];
    size_t off = 0;
    while (off < data->size) {
        size_t n = data->size - off;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (fread(buf, 1, n, f) != n || memcmp(buf, data->bytes + off, n) != 0) break;
        off += n;
    }
    bool ok = off == data->size && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    return ok;
}

#ifdef NK_PSAR_FONT_TEST
static bool install_fault(const char *point) {
    const char *fail = getenv("NK_PSAR_FAIL");
    const char *also = getenv("NK_PSAR_FAIL_ALSO");
    const char *stop = getenv("NK_PSAR_INTERRUPT");
    if (stop && (!strcmp(stop, point) || (!strcmp(stop, "1") && !strcmp(point, "journal-write"))))
        _Exit(86);
    return (fail && !strcmp(fail, point)) || (also && !strcmp(also, point));
}
#else
#define install_fault(point) false
#endif

/* What stopped a copy of the live cache. UNREADABLE: a file is there and could not be read now.
 * INVALID: a name is no font cache file (a folder, a link, empty or too large). */
typedef enum {
    INSTALL_COPY_OK, INSTALL_COPY_UNREADABLE, INSTALL_COPY_INVALID, INSTALL_COPY_WRITE_FAILED
} InstallCopy;

/* Copy only the cache's known files, with the same size bounds as the reader. */
static InstallCopy install_copy_cache_file(const char *live, const char *staged,
                                           const char *name, uint64_t limit) {
    char from[NK_MAX_PATH], to[NK_MAX_PATH];
    uint64_t left = 0;
    if (!install_path(from, live, name) || !install_path(to, staged, name)) return INSTALL_COPY_WRITE_FAILED;
    NkEntryKind kind = nk_platform_inspect_entry(from, &left);
    if (kind == NK_ENTRY_MISSING) return INSTALL_COPY_OK;
    if (kind == NK_ENTRY_UNKNOWN) return INSTALL_COPY_UNREADABLE;
    if (kind != NK_ENTRY_FILE || left == 0 || left > limit) return INSTALL_COPY_INVALID;
    FILE *in = install_fault("cache-open") ? NULL : nk_platform_open_regular_file(from);
    if (!in) return INSTALL_COPY_UNREADABLE;
    FILE *out = install_fault("cache-copy") ? NULL : nk_platform_fopen_private(to, "wbx");
    InstallCopy copy = out ? INSTALL_COPY_OK : INSTALL_COPY_WRITE_FAILED;
    uint8_t buf[8192];
    while (copy == INSTALL_COPY_OK && left != 0) {
        size_t n = left < sizeof(buf) ? (size_t)left : sizeof(buf);
        if (install_fault("cache-read") || fread(buf, 1, n, in) != n) copy = INSTALL_COPY_UNREADABLE;
        else if (fwrite(buf, 1, n, out) != n) copy = INSTALL_COPY_WRITE_FAILED;
        left -= n;
    }
    if (copy == INSTALL_COPY_OK && (fgetc(in) != EOF || ferror(in))) copy = INSTALL_COPY_UNREADABLE;
    fclose(in);
    if (out && fclose(out) != 0 && copy == INSTALL_COPY_OK) copy = INSTALL_COPY_WRITE_FAILED;
    return copy;
}

static const char *install_cache_name(size_t index) {
    if (index == 0) return NK_FONT_SLOT_JAPANESE_FILE;
    if (index == 1) return NK_FONT_SLOT_KOREAN_FILE;
    return nk_font_latin_index_filename((int)index - 2);
}

static InstallCopy install_clone_cache(const char *live, const char *staged) {
    InstallCopy copy = install_copy_cache_file(live, staged, NK_FONT_MANIFEST_NAME, 1024u * 1024u);
    if (copy == INSTALL_COPY_OK)
        copy = install_copy_cache_file(live, staged, NK_FONT_SLOT_LATIN_FILE, NK_FONT_PGF_MAX_BYTES);
    for (size_t i = 0; copy == INSTALL_COPY_OK && i < NK_FONT_PSP_FONT_COUNT; ++i)
        copy = install_copy_cache_file(live, staged, install_cache_name(i), NK_FONT_PGF_MAX_BYTES);
    return copy;
}

static bool install_directory_or_missing(const char *path) {
    NkEntryKind kind = install_entry(path);
    return kind == NK_ENTRY_DIRECTORY || kind == NK_ENTRY_MISSING;
}

static bool install_sync_file(const char *path) {
    FILE *f = nk_fopen_utf8(path, "rb+");
    if (!f) return false;
    bool ok = nk_platform_sync_file(f);
    return fclose(f) == 0 && ok;
}

/* The cache has fixed filenames. Record only missing slots, before adding
 * any of them. No names or paths from this record are ever used. */
typedef struct {
    char digest[NK_FONT_PSP_FONT_COUNT][65];
} PendingFonts;

/* A hard exit can bypass rollback. Under the writer lock, recover only
 * matching files still outside the live manifest. A changed file belongs
 * to someone else. A listed file survived the commit and must stay. */
static bool install_recover(const char *root, const char *cache, const char *pending,
                            const char *manifest, const char *stage) {
    PendingFonts record;
    uint64_t size;
    NkEntryKind kind = nk_platform_inspect_entry(pending, &size);
    if (kind == NK_ENTRY_MISSING) return true;
    if (kind != NK_ENTRY_FILE || size != sizeof(record)) return false;
    FILE *f = nk_platform_open_regular_file(pending);
    if (!f) return false;
    bool ok = fread(&record, sizeof(record), 1, f) == 1;
    if (fclose(f) || !ok) return false;
    kind = install_entry(manifest);
    if (kind != NK_ENTRY_MISSING && kind != NK_ENTRY_FILE) return false;
    for (int i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        char path[NK_MAX_PATH], reason[NK_FONT_TEXT_MAX];
        NkFontInspection inspection;
        if (!record.digest[i][0]) continue;
        if (!install_path(path, cache, install_cache_name(i))) return false;
        if (install_entry(path) == NK_ENTRY_MISSING) continue;
        if (install_entry(path) != NK_ENTRY_FILE ||
            !nk_font_inspect_pgf(path, &inspection, NULL, 0)) return false;
        if (memcmp(inspection.sha256, record.digest[i], sizeof(inspection.sha256))) continue;
        if (kind == NK_ENTRY_FILE) {
            f = nk_platform_open_regular_file(path);
            if (!f) return false;
            NkFontSlotCheck check = i < 2
                ? nk_font_check_cache_slot_file(root, i ? NK_FONT_SLOT_KOREAN : NK_FONT_SLOT_JAPANESE,
                                                f, reason, sizeof(reason), NULL)
                : nk_font_check_cache_latin_index_file(root, i - 2, f, reason, sizeof(reason));
            fclose(f);
            if (check == NK_FONT_SLOT_CHECK_OK) continue;
            if (check != NK_FONT_SLOT_CHECK_NOT_LISTED) return false;
        }
        /* The marker alone cannot authorize deletion. Preserve the unlisted
         * copy next to this run's random stage, outside both live trees. */
        char saved[NK_MAX_PATH];
        int n = snprintf(saved, sizeof(saved), "%s-recovered-%d", stage, i);
        if (n < 0 || n >= NK_MAX_PATH || nk_rename_noreplace_utf8(path, saved)) return false;
    }
    return nk_platform_sync_dir(cache) && !nk_remove_utf8(pending);
}

/* Clone the live cache into the stage and check it there. A refusal sets its own status and
 * message: a cache that can't be read now, or is damaged, is not one that differs from the
 * disc's fonts. */
static bool install_preflight(const char *cache, const char *stage, const char *stage_cache,
                              const bool *accepted, const FontData *fonts,
                              const char **status, const char **message) {
    InstallCopy copy = install_clone_cache(cache, stage_cache);
    if (copy == INSTALL_COPY_UNREADABLE) {
        *status = "PSAR_FONT_CACHE_UNREADABLE";
        *message = "Could not read your imported fonts";
        return false;
    }
    if (copy == INSTALL_COPY_WRITE_FAILED) {
        *message = "Could not stage your imported fonts";
        return false;
    }
    const char *const write_status = *status;
    const char *const write_message = *message;
    if (copy == INSTALL_COPY_INVALID ||
        nk_font_check_cache(stage, NULL, 0) == NK_FONT_STATUS_INVALID) {
        *status = "PSAR_FONT_CACHE_DAMAGED";
        *message = "Your imported fonts or their list are damaged";
        return false;
    }
    *status = "PSAR_FONT_CACHE_CONFLICT";
    *message = "Check your imported fonts before getting fonts from a disc";
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        char path[NK_MAX_PATH];
        if (!accepted[i]) continue;
        /* The staged copy holds the live bytes, so nothing live is read a second time here. */
        if (!install_path(path, stage_cache, install_cache_name(i)) ||
            (install_entry(path) != NK_ENTRY_MISSING && !install_same_font(path, &fonts[i]))) return false;
    }
    *status = write_status;
    *message = write_message;
    return true;
}

/* Publish the staged firmware font directory without ever replacing an existing
 * destination. Prefer an atomic no-replace directory rename; where it
 * fails, create the destination exclusively and move each validated
 * font file with no-replace rename, rolling back on failure and marking the
 * directory incomplete while moves are in flight so a hard interruption can
 * be resumed cleanly without weakening conflict detection. */
static const char *publish_firmware_dir(const char *fw, const char *fw_version,
                                        const char *flash, const char *fw_fonts,
                                        const char *fw_incomplete, const char *source,
                                        bool fw_resume,
                                        const bool accepted[NK_FONT_PSP_FONT_COUNT],
                                        const FontData fonts[NK_FONT_PSP_FONT_COUNT]) {
    char from[NK_MAX_PATH], path[NK_MAX_PATH];
    if (install_fault("firmware-mkdir") || !install_directory(fw) ||
        !install_directory(fw_version) || !install_directory(flash) ||
        install_fault("firmware-rename"))
        return ". Retry to save the firmware copy";

    if (!fw_resume) {
        int moved = install_fault("firmware-rename-dir-unsupported") ? -1
                    : nk_rename_noreplace_utf8(source, fw_fonts);
        if (moved == 0) {
            if (install_fault("firmware-sync") || !nk_platform_sync_dir(flash))
                return ". Could not sync the firmware copy";
            return "";
        }
        if (moved == 1) return ". Retry to save the firmware copy";
    }

    bool created_dir = false;
    if (!fw_resume) {
        if (install_fault("firmware-fallback-mkdir") ||
            nk_platform_mkdir_exclusive_private(fw_fonts) != 0)
            return ". Retry to save the firmware copy";
        created_dir = true;
        if (install_fault("firmware-fallback-marker") || !install_write(fw_incomplete, "", 0)) {
            (void)nk_platform_remove_empty_dir(fw_fonts);
            return ". Retry to save the firmware copy";
        }
        (void)nk_platform_sync_dir(fw_fonts);
    }

    bool fw_moved[NK_FONT_PSP_FONT_COUNT] = {0};
    bool ok = true;
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        if (!accepted[i]) continue;
        if (!install_path(from, source, font_names[i]) ||
            !install_path(path, fw_fonts, font_names[i])) {
            ok = false;
            break;
        }
        if (fw_resume && install_entry(path) != NK_ENTRY_MISSING) {
            if (!install_same_font(path, &fonts[i])) {
                ok = false;
                break;
            }
            continue;
        }
        char fault_name[64];
        snprintf(fault_name, sizeof(fault_name), "firmware-file-%s", font_names[i]);
        if (install_fault("firmware-file") || install_fault(fault_name) ||
            nk_rename_noreplace_utf8(from, path) != 0) {
            ok = false;
            break;
        }
        fw_moved[i] = true;
    }

    if (!ok) {
        bool rolled_back = true;
        for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
            if (fw_moved[i] && (!install_path(path, fw_fonts, font_names[i]) ||
                !install_same_font(path, &fonts[i]) || nk_remove_utf8(path) != 0))
                rolled_back = false;
        }
        if (rolled_back && created_dir && nk_remove_utf8(fw_incomplete) == 0)
            (void)nk_platform_remove_empty_dir(fw_fonts);
        return ". Retry to save the firmware copy";
    }

    if (install_fault("firmware-sync") || !nk_platform_sync_dir(fw_fonts))
        return ". Could not sync the firmware copy";
    if (install_fault("firmware-marker-remove") || nk_remove_utf8(fw_incomplete) != 0)
        return ". Retry to save the firmware copy";
    if (!nk_platform_sync_dir(fw_fonts) || !nk_platform_sync_dir(flash))
        return ". Could not sync the firmware copy";
    return "";
}

static bool publish_fonts(const char *root, const char *version, FontData fonts[NK_FONT_PSP_FONT_COUNT],
                          NkPsarFontResult *result) {
    char data_root[NK_MAX_PATH], stage[NK_MAX_PATH], source[NK_MAX_PATH];
    char cache_parent[NK_MAX_PATH], cache[NK_MAX_PATH];
    char stage_fonts[NK_MAX_PATH], stage_cache[NK_MAX_PATH];
    char fw[NK_MAX_PATH], fw_version[NK_MAX_PATH], flash[NK_MAX_PATH], fw_fonts[NK_MAX_PATH];
    char fw_incomplete[NK_MAX_PATH];
    char live_manifest[NK_MAX_PATH], stage_manifest[NK_MAX_PATH], lock_path[NK_MAX_PATH];
    char stage_leaf[64], pending[NK_MAX_PATH], stage_pending[NK_MAX_PATH];
    PendingFonts record = {0};
    bool journaled = false, new_lock = false, new_cache = false, new_parent = false;
    bool fw_resume = false;
    bool added[NK_FONT_PSP_FONT_COUNT] = {0};
    bool cache_synced = false, record_removed = false;
    const char *firmware_warning = "";
    char path[NK_MAX_PATH], from[NK_MAX_PATH];
    const char *status = "PSAR_FONT_WRITE_FAILED";
    const char *message = "Could not prepare folders for the fonts";
    bool accepted[NK_FONT_PSP_FONT_COUNT] = {0};
    unsigned count = 0;
    uint32_t nonce[4];
    NkFileLock lock = {0};
    bool locked = false, committed = false;
    char import_error[NK_FONT_TEXT_MAX];
    NkFontImportResult *imported = NULL;

    bool any = false;
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) any |= fonts[i].bytes != NULL;
    if (!any) return refuse(result, "PSAR_FONT_NONE", "No PSP fonts found");

    if (!install_directory(root) || !nk_platform_real_path(root, data_root, sizeof(data_root)) ||
        !nk_platform_random_bytes(nonce, sizeof(nonce)))
        return refuse(result, status, message);
    snprintf(stage_leaf, sizeof(stage_leaf), ".psar-fonts-%08lx%08lx%08lx%08lx",
             (unsigned long)nonce[0], (unsigned long)nonce[1],
             (unsigned long)nonce[2], (unsigned long)nonce[3]);
    if (!install_path(stage, data_root, stage_leaf) ||
        install_entry(stage) != NK_ENTRY_MISSING || !install_directory(stage))
        return refuse(result, status, message);

    if (!install_path(source, stage, "font") || !install_directory(source)) goto done;

    message = "Could not stage the fonts";
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        if (!fonts[i].bytes) continue;
        if (!install_path(path, source, font_names[i]) ||
            !install_write(path, fonts[i].bytes, fonts[i].size)) goto done;
        NkFontInspection inspection;
        int slot = i == 0 ? NK_FONT_SLOT_JAPANESE :
                   i == 1 ? NK_FONT_SLOT_KOREAN : NK_FONT_SLOT_LATIN;
        if (nk_font_inspect_pgf(path, &inspection, NULL, 0) && inspection.slot == slot) {
            accepted[i] = true;
            memcpy(record.digest[i], inspection.sha256, sizeof(inspection.sha256));
            ++count;
        } else if (nk_remove_utf8(path) != 0) {
            goto done;
        }
    }
    if (count == 0) {
        status = "PSAR_FONT_NONE";
        message = "No valid PSP fonts found";
        goto done;
    }

    /* Check every live component before descending into it. A refusal must
     * not create the other tree, even on a first import. */
    message = "Could not prepare the firmware font folder";
    if (!install_path(fw, data_root, "firmware") || !install_directory_or_missing(fw) ||
        !install_path(fw_version, fw, version) || !install_directory_or_missing(fw_version) ||
        !install_path(flash, fw_version, "flash0") || !install_directory_or_missing(flash) ||
        !install_path(fw_fonts, flash, "font") ||
        !install_path(fw_incomplete, fw_fonts, ".psar-fonts-incomplete")) goto done;
    NkEntryKind fw_kind = install_entry(fw_fonts);
    if (fw_kind != NK_ENTRY_MISSING) {
        bool same = fw_kind == NK_ENTRY_DIRECTORY;
        if (same) {
            NkEntryKind marker_kind = install_entry(fw_incomplete);
            if (marker_kind == NK_ENTRY_FILE) fw_resume = true;
            else if (marker_kind != NK_ENTRY_MISSING) same = false;
        }
        for (size_t i = 0; same && i < NK_FONT_PSP_FONT_COUNT; ++i) {
            if (!accepted[i]) continue;
            if (!install_path(path, fw_fonts, font_names[i])) {
                same = false;
                break;
            }
            if (fw_resume && install_entry(path) == NK_ENTRY_MISSING) continue;
            same = install_same_font(path, &fonts[i]);
        }
        if (!same) {
            status = "PSAR_FONT_FIRMWARE_CONFLICT";
            message = "The firmware font folder already contains a different set";
            goto done;
        }
    }

    message = "Could not prepare the font cache";
    if (!install_path(cache_parent, data_root, NK_FONT_CACHE_PARENT) || !install_directory_or_missing(cache_parent) ||
        !install_path(cache, cache_parent, NK_FONT_CACHE_SUBDIR) || !install_directory_or_missing(cache) ||
        !install_path(stage_fonts, stage, NK_FONT_CACHE_PARENT) || !install_directory(stage_fonts) ||
        !install_path(stage_cache, stage_fonts, NK_FONT_CACHE_SUBDIR) || !install_directory(stage_cache) ||
        !install_path(live_manifest, cache, NK_FONT_MANIFEST_NAME) ||
        !install_path(stage_manifest, stage_cache, NK_FONT_MANIFEST_NAME) ||
        !install_path(pending, cache, ".psar-fonts-pending") ||
        !install_path(stage_pending, stage, "pending") ||
        !install_path(lock_path, cache, ".font-cache.lock")) goto done;

    NkEntryKind lock_kind = install_entry(lock_path);
    if (lock_kind == NK_ENTRY_MISSING) {
        /* No writer lock yet. Check for conflicts without creating it, then
         * take a fresh snapshot under the lock in case another writer won. */
        if (install_entry(pending) != NK_ENTRY_MISSING) goto done;
        if (!install_preflight(cache, stage, stage_cache, accepted, fonts, &status, &message)) goto done;
        if (!nk_platform_remove_tree(stage_cache, NULL) || !install_directory(stage_cache)) goto done;
        new_parent = install_entry(cache_parent) == NK_ENTRY_MISSING;
        new_cache = install_entry(cache) == NK_ENTRY_MISSING;
        if (!install_directory(cache_parent) || !install_directory(cache)) goto done;
    }
    lock_kind = install_entry(lock_path);
    if ((lock_kind != NK_ENTRY_MISSING && lock_kind != NK_ENTRY_FILE) ||
        install_fault("lock") || !nk_platform_file_lock_acquire(&lock, lock_path, 0)) {
        message = "Could not lock the font cache";
        goto done;
    }
    locked = true;
    new_lock = lock_kind == NK_ENTRY_MISSING;
    if (!install_recover(data_root, cache, pending, live_manifest, stage)) {
        status = "PSAR_FONT_RECOVERY_REQUIRED";
        message = "Could not finish recovering an interrupted font import";
        goto done;
    }
    if (!install_preflight(cache, stage, stage_cache, accepted, fonts, &status, &message)) goto done;
    imported = calloc(1, sizeof(*imported));
    if (!imported || !nk_font_import_folder(stage, source, NULL, imported, import_error, sizeof(import_error)) ||
        imported->imported_count != (int)count || nk_font_check_cache(stage, NULL, 0) != NK_FONT_STATUS_OK) {
        message = "Could not validate the staged font cache";
        goto done;
    }

    message = "Could not publish the font cache";
    if (install_fault("source-sync") || !nk_platform_sync_dir(source) ||
        install_fault("manifest-file-sync") || !install_sync_file(stage_manifest)) goto done;
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        if (!accepted[i]) continue;
        const char *name = install_cache_name(i);
        if (!install_path(path, cache, name) || !install_path(from, stage_cache, name)) goto done;
        if (install_entry(path) != NK_ENTRY_MISSING) {
            if (!install_same_font(path, &fonts[i])) goto done;
            memset(record.digest[i], 0, sizeof(record.digest[i]));
        } else if (install_fault("file-sync") || !install_sync_file(from)) goto done;
    }
    if (install_fault("journal-write") || !install_write(stage_pending, &record, sizeof(record)) ||
        install_fault("journal-rename") || nk_rename_noreplace_utf8(stage_pending, pending) != 0) goto done;
    journaled = true;
    if (install_fault("journal-sync") || !nk_platform_sync_dir(cache)) goto done;
    for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
        if (!record.digest[i][0]) continue;
        const char *name = install_cache_name(i);
        if (!install_path(path, cache, name) || !install_path(from, stage_cache, name) ||
            install_fault(name) || nk_rename_noreplace_utf8(from, path) != 0) goto done;
        added[i] = true;
    }
    if (install_fault("cache-sync") || !nk_platform_sync_dir(cache) ||
        install_fault("manifest-rename") || nk_rename_utf8(stage_manifest, live_manifest) != 0) goto done;

    /* Commit point. The reader now sees every new slot. All subsequent
     * failures must keep the count and tell the user what was incomplete. */
    committed = true;
    result->count = count;
    cache_synced = !install_fault("manifest-sync") && nk_platform_sync_dir(cache);
    if (fw_kind == NK_ENTRY_MISSING || fw_resume) {
        firmware_warning = publish_firmware_dir(fw, fw_version, flash, fw_fonts,
                                                fw_incomplete, source, fw_resume,
                                                accepted, fonts);
    }
    record_removed = !install_fault("journal-remove") && nk_remove_utf8(pending) == 0;

done:
    free(imported);
    if (!committed && journaled) {
        bool restored = true;
        for (size_t i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) {
            if (added[i] && (!install_path(path, cache, install_cache_name(i)) ||
                !install_same_font(path, &fonts[i]) || install_fault("rollback") ||
                nk_remove_utf8(path))) restored = false;
        }
        if (!restored || !nk_platform_sync_dir(cache) || nk_remove_utf8(pending)) {
            status = "PSAR_FONT_RECOVERY_REQUIRED";
            message = "Font import interrupted. Retry to recover unlisted files";
            new_lock = false;
        }
    }
    if (locked) {
        if (!committed && new_lock && nk_remove_utf8(lock_path)) message = "Could not remove the new cache lock";
        nk_platform_file_lock_release(&lock);
    }
    if (!committed && new_cache) nk_platform_remove_empty_dir(cache);
    if (!committed && new_parent) nk_platform_remove_empty_dir(cache_parent);
    bool removed = !install_fault("stage-remove") && nk_platform_remove_tree(stage, NULL);
    if (!committed) {
        if (!removed) return refuse(result, "PSAR_FONT_WRITE_FAILED", "Could not remove the temporary font folder");
        return refuse(result, status, message);
    }
    result->warning = !cache_synced || *firmware_warning || !record_removed || !removed;
    result->status = result->warning ? "PSAR_FONT_INSTALLED_WITH_WARNING" :
                     count == NK_FONT_PSP_FONT_COUNT ? "PSAR_FONT_OK" : "PSAR_FONT_PARTIAL";
    snprintf(result->message, sizeof(result->message), "%u of %u fonts found%s%s%s%s",
             count, (unsigned)NK_FONT_PSP_FONT_COUNT, cache_synced ? "" : ". Could not sync the font cache",
             firmware_warning, record_removed ? "" : ". Could not remove the font import record",
             removed ? "" : ". Could not remove the temporary font folder");
    return true;
}

bool nk_psp_import_fonts(const char *input_path, bool disc, const char *data_root,
                         NkPsarFontResult *result) {
    Archive archive = {0};
    FontData fonts[NK_FONT_PSP_FONT_COUNT] = {0};
    char root[NK_MAX_PATH], version[5];
    if (!result) return false;
    memset(result, 0, sizeof(*result));
    archive.result = result;
    archive.disc = disc;
    nk_psp_ctx_init(&archive.ctx, NULL);
    if (!data_root) {
        if (!nk_platform_resolve_app_data_dir(root, sizeof(root)))
            return refuse(result, "PSAR_FONT_WRITE_FAILED", "Could not find your data folder");
        data_root = root;
    }
    if (!*data_root || nk_shared_path_is_device(data_root))
        return refuse(result, "PSAR_FONT_WRITE_FAILED", "Invalid data folder");
    if (!input_path || nk_shared_path_is_device(input_path) ||
        !(archive.file = nk_platform_open_regular_file(input_path)))
        return refuse(result, "PSAR_FONT_READ_FAILED", "Could not open the disc or updater");
    /* Disable CRT read-ahead before any stream operation. Even the byte
     * immediately after an entry description may belong to the boot loader. */
    int64_t size = -1;
    if (setvbuf(archive.file, NULL, _IONBF, 0) == 0 && !nk_fseek64(archive.file, 0, SEEK_END))
        size = nk_ftell64(archive.file);
    bool ok;
    if (size < 0) {
        ok = read_failed(&archive);
    } else {
        archive.end = (uint64_t)size;
        ok = locate(&archive, disc) && read_index(&archive, version) && walk(&archive, fonts);
    }
    fclose(archive.file);
    nk_secure_zero(archive.expanded, sizeof(archive.expanded));
    nk_keystore_free(archive.keys);
    if (ok) ok = publish_fonts(data_root, version, fonts, result);
    for (int i = 0; i < NK_FONT_PSP_FONT_COUNT; ++i) free(fonts[i].bytes);
    return ok;
}
