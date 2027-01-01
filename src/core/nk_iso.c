/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * Reads a user's PSP disc image (ISO 9660): opens it, finds files by path,
 * reads PARAM.SFO for the disc ID and title (nk_iso_inspect), works out what
 * kind of executable each candidate is (plain MIPS ELF, encrypted, PBP, or
 * unusable), and extracts files. nk_iso_extract_game() copies EBOOT.BIN and
 * the title's content folders under PSP_GAME/USRDIR into a staging folder,
 * refusing names that would escape it or collide on the host's file system.
 * The image is untrusted input: every size and offset read from it is checked
 * before use.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "nk_iso.h"
#include "../rt/prx_loader.h"
#include "nk_shared_helpers.h"
#ifndef NK_ISO_NO_PLAYER_EXTRAS
#include "nk_platform.h"
#include "nk_xb.h"
#include "../rt/asset_index.h"   /* sr_vfs_host_name_from_disc: how a disc name is stored */
#endif
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_MSC_VER)
#include <strings.h>
#endif

/* Overflow-checked size arithmetic from portable-snippets (CC0, pinned in
   third_party/portable-snippets/PROVENANCE.md). The header declares
   __int128 helpers, which -Wpedantic reports, so it is included quietly. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "../../third_party/portable-snippets/safe-math/safe-math.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

#if defined(_MSC_VER)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define strtok_r strtok_s
#endif

#define SECTOR_SIZE 2048
#define PVD_SECTOR 16
#define NK_ISO_MAX_DEPTH 16
/* Upper bound on a directory extent we are willing to buffer. A root or
   PSP_GAME extent recorded above this (or as zero) makes the image invalid.
   Every reader must agree: two different limits for the same field mean the
   inspect and extract paths disagree about what a valid image looks like. */
#define NK_ISO_MAX_DIR_BYTES (512u * 1024u)
/* The longest disc path a lookup resolves: NK_ISO_MAX_DEPTH components of at
   most 222 bytes (a 255-byte record less its 33-byte header) plus separators
   fit, and so does every path the module walk builds. */
#define NK_ISO_LOOKUP_MAX_PATH_BYTES 4096u
_Static_assert(NK_ISO_LOOKUP_MAX_PATH_BYTES >= NK_ISO_MODULE_TREE_MAX_PATH_BYTES,
               "a lookup must accept every path the module walk builds");
_Static_assert(NK_ISO_LOOKUP_MAX_PATH_BYTES > NK_ISO_MAX_DEPTH * 223u,
               "a lookup must accept every path of NK_ISO_MAX_DEPTH components");
#define NK_ISO_MAX_EXECUTABLE_BYTES (512u * 1024u * 1024u)

/* SFO Header Magic: \x00PSF */
static const uint8_t SFO_MAGIC[8] = { 0x00, 'P', 'S', 'F', 0x01, 0x01, 0x00, 0x00 };

/* Safe helper to read uint32 little-endian */
static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Safe helper to read uint16 little-endian */
static inline uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

/* ECMA-119 7.2.3. Zero cannot identify a volume in a set. */
static uint16_t nk_iso_volume_sequence(const uint8_t *p) {
    uint16_t sequence = read_le16(p);
    return sequence == ((uint16_t)p[2] << 8 | p[3]) ? sequence : 0;
}

/* Safe helper to read uint32 big-endian */
static inline uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline int nk_iso_fseek64(FILE *f, int64_t offset, int whence) {
#if defined(_WIN32) || defined(_WIN64)
    return _fseeki64(f, offset, whence);
#else
    return fseeko(f, (off_t)offset, whence);
#endif
}

static inline int64_t nk_iso_ftell64(FILE *f) {
#if defined(_WIN32) || defined(_WIN64)
    return _ftelli64(f);
#else
    return (int64_t)ftello(f);
#endif
}

struct NkIsoReader {
    FILE *f;
    uint64_t file_size;
    uint32_t root_lba;
    uint32_t root_size;
    uint16_t volume_sequence;
    char volume_id[33];
    uint64_t directory_bytes_read;
#ifndef NK_ISO_NO_PLAYER_EXTRAS
    NkIsoReadAt read_at;
    void *context;
#endif
};

const char *nk_iso_reader_volume_id(const NkIsoReader *reader) {
    return reader ? reader->volume_id : "";
}

uint64_t nk_iso_reader_directory_bytes_read(const NkIsoReader *reader) {
    return reader ? reader->directory_bytes_read : 0;
}

uint64_t nk_iso_reader_file_size(const NkIsoReader *reader) {
    return reader ? reader->file_size : 0;
}

/* The root directory extent named by a primary volume descriptor. Every
   reader in this file applies this one rule, so they agree on which images
   are valid: both-endian copies equal (ECMA-119 7.3.3), a size above zero and
   at most NK_ISO_MAX_DIR_BYTES, and the extent inside the file. */
static bool nk_iso_pvd_root_extent(const uint8_t *pvd, uint64_t file_size,
                                   uint32_t *out_lba, uint32_t *out_size) {
    uint32_t root_lba_le = read_le32(&pvd[158]);
    uint32_t root_lba_be = read_be32(&pvd[162]);
    uint32_t root_sz_le = read_le32(&pvd[166]);
    uint32_t root_sz_be = read_be32(&pvd[170]);
    if (root_lba_le != root_lba_be || root_sz_le != root_sz_be) return false;
    uint64_t root_offset = (uint64_t)root_lba_le * SECTOR_SIZE;
    if (root_offset > file_size || (uint64_t)root_sz_le > file_size - root_offset ||
        root_sz_le == 0 || root_sz_le > NK_ISO_MAX_DIR_BYTES) return false;
    *out_lba = root_lba_le;
    *out_size = root_sz_le;
    return true;
}

static NkIsoReader *open_volume(const uint8_t *pvd, uint64_t file_size) {
    uint32_t root_lba_le, root_sz_le;
    if (pvd[0] != 0x01 || memcmp(&pvd[1], "CD001", 5) != 0 ||
        !nk_iso_pvd_root_extent(pvd, file_size, &root_lba_le, &root_sz_le)) return NULL;
    NkIsoReader *reader = calloc(1, sizeof(*reader));
    if (!reader) return NULL;
    reader->file_size = file_size;
    reader->root_lba = root_lba_le;
    reader->root_size = root_sz_le;
    /* Only split files require a usable volume sequence. */
    reader->volume_sequence = nk_iso_volume_sequence(pvd + 124);

    memcpy(reader->volume_id, &pvd[40], 32);
    reader->volume_id[32] = '\0';
    for (int i = 31; i >= 0; i--) {
        if (reader->volume_id[i] == ' ' || reader->volume_id[i] == '\0') {
            reader->volume_id[i] = '\0';
        } else {
            break;
        }
    }

    return reader;
}

#ifndef NK_ISO_NO_PLAYER_EXTRAS
NkIsoReader *nk_iso_reader_open_blocks(NkIsoReadAt read_at, void *context, uint64_t size) {
    uint8_t pvd[SECTOR_SIZE];
    if (!read_at || size < (PVD_SECTOR + 1u) * SECTOR_SIZE ||
        !read_at(context, PVD_SECTOR * SECTOR_SIZE, pvd, sizeof(pvd))) return NULL;
    NkIsoReader *reader = open_volume(pvd, size);
    if (reader) {
        reader->read_at = read_at;
        reader->context = context;
    }
    return reader;
}

#endif

NkIsoReader *nk_iso_reader_open(const char *iso_path) {
    if (!iso_path || !iso_path[0]) return NULL;
    /* Every reader of a disc image opens it here: a path that names a Windows device (\\.\,
       \??\, a reserved name such as NUL or COM1) is never opened (#3337). */
    if (nk_shared_path_is_device(iso_path)) return NULL;

    FILE *f = nk_fopen_utf8(iso_path, "rb");
    if (!f) return NULL;

    if (nk_iso_fseek64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    int64_t raw_sz = nk_iso_ftell64(f);
    if (raw_sz <= 0 || (uint64_t)raw_sz < (uint64_t)(PVD_SECTOR + 1) * SECTOR_SIZE) {
        fclose(f);
        return NULL;
    }
    uint64_t file_size = (uint64_t)raw_sz;

    uint8_t pvd[SECTOR_SIZE];
    if (nk_iso_fseek64(f, (int64_t)PVD_SECTOR * SECTOR_SIZE, SEEK_SET) != 0 ||
        fread(pvd, 1, SECTOR_SIZE, f) != SECTOR_SIZE) {
        fclose(f);
        return NULL;
    }

    NkIsoReader *reader = open_volume(pvd, file_size);
    if (reader) reader->f = f;
    else fclose(f);
    return reader;
}

void nk_iso_reader_close(NkIsoReader *reader) {
    if (!reader) return;
    if (reader->f) {
        fclose(reader->f);
        reader->f = NULL;
    }
    free(reader);
}

int nk_iso_reader_read(NkIsoReader *reader, uint32_t lba, uint64_t offset, void *dst, uint32_t bytes) {
    if (!reader || !dst) return -1;
    if (bytes == 0) return 0;

    uint64_t file_pos = ((uint64_t)lba * SECTOR_SIZE) + offset;
    if (file_pos >= reader->file_size) {
        return 0; /* EOF */
    }

    uint64_t available = reader->file_size - file_pos;
    if ((uint64_t)bytes > available) {
        bytes = (uint32_t)available;
    }

#ifndef NK_ISO_NO_PLAYER_EXTRAS
    if (reader->read_at)
        return reader->read_at(reader->context, file_pos, dst, bytes) ? (int)bytes : -1;
#endif
    if (!reader->f) return -1;
    if (nk_iso_fseek64(reader->f, (int64_t)file_pos, SEEK_SET) != 0) {
        return -1;
    }

    clearerr(reader->f);
    size_t got = fread(dst, 1, bytes, reader->f);
    if (got < bytes && ferror(reader->f)) return -1;
    return (int)got;
}

/* ISO 9660 identifiers carry a file version as a trailing ';' followed by one or more ASCII
 * digits, as in "NAME.BIN;1". Only that suffix is a version: any other ';' is part of the name,
 * which Windows accepts. Every place that strips a version goes through this helper. Returns the
 * identifier length without the version suffix. */
static size_t nk_iso_name_without_version(const char *name, size_t length) {
    size_t digits = length;
    while (digits > 0 && name[digits - 1] >= '0' && name[digits - 1] <= '9') digits--;
    if (digits < length && digits > 0 && name[digits - 1] == ';') return digits - 1;
    return length;
}

#ifdef NK_ISO_NO_PLAYER_EXTRAS
/* Runtime directory extensions. Inspection, module discovery and extraction keep
 * their primary-volume contract and never use these names as host paths. */
typedef struct {
    uint32_t lba, size;
} NkIsoExtent;

static bool nk_iso_refuse(const char *reason) {
    fprintf(stderr, "%s: disc operation refused\n", reason);
    return false;
}

static bool nk_iso_span(const NkIsoReader *reader, NkIsoExtent extent) {
    uint64_t start = (uint64_t)extent.lba * SECTOR_SIZE;
    return start <= reader->file_size && extent.size <= reader->file_size - start;
}

/* A damaged list of long names (Joliet) hides no file: every file has its plain name in the
 * primary list too, so the image is read without the long names (#5901). */
static bool nk_iso_without_joliet(NkIsoExtent *root, const char *reason) {
    fprintf(stderr, "%s: the disc's list of long file names is damaged; its plain names are used\n",
            reason);
    *root = (NkIsoExtent){0, 0};
    return true;
}

/* ECMA-119 volume descriptor sequence. Old primary-only images need not have
 * a terminator. Once Joliet is advertised require a complete descriptor set: a damaged one gives
 * no Joliet root. False only when the image cannot be read. */
static bool nk_iso_joliet_root(NkIsoReader *reader, NkIsoExtent *root) {
    uint8_t vd[SECTOR_SIZE];
    unsigned level = 0;
    for (uint64_t pos = (PVD_SECTOR + 1u) * SECTOR_SIZE; pos < reader->file_size; pos += SECTOR_SIZE) {
        size_t n = reader->file_size - pos < SECTOR_SIZE ? (size_t)(reader->file_size - pos) : SECTOR_SIZE;
        if (nk_iso_fseek64(reader->f, (int64_t)pos, SEEK_SET) || fread(vd, 1, n, reader->f) != n)
            return nk_iso_refuse("ISO_DESCRIPTOR_READ");
        if (n < 6 || memcmp(vd + 1, "CD001", 5)) {
            if (vd[0] == 2 && (n < 6 || (n >= 91 && vd[88] == '%' && vd[89] == '/')))
                return nk_iso_without_joliet(root, "ISO_MALFORMED_DESCRIPTOR");
            break;
        }
        if (n < SECTOR_SIZE) return nk_iso_without_joliet(root, "ISO_MALFORMED_DESCRIPTOR");
        if (vd[0] == 255)
            return !level || vd[6] == 1 || nk_iso_without_joliet(root, "ISO_MALFORMED_DESCRIPTOR");
        /* An enhanced ISO 9660 descriptor can also have type 2. Only
         * apply the Joliet version check after identifying its escapes. */
        if (vd[0] != 2 || vd[88] != '%' || vd[89] != '/') continue;
        unsigned rank = vd[90] == '@' ? 1 : vd[90] == 'C' ? 2 : vd[90] == 'E' ? 3 : 0;
        if (!rank || vd[6] != 1 || (vd[7] & 1))
            return nk_iso_without_joliet(root, "ISO_MALFORMED_DESCRIPTOR");
        NkIsoExtent extent;
        if (vd[156] != 34 || vd[157] || vd[181] != 2 || vd[188] != 1 || vd[189] ||
            !nk_iso_pvd_root_extent(vd, reader->file_size, &extent.lba, &extent.size))
            return nk_iso_without_joliet(root, "ISO_JOLIET_ROOT");
        if (rank > level) {
            level = rank;
            *root = extent;
        }
    }
    return !level || nk_iso_without_joliet(root, "ISO_MALFORMED_DESCRIPTOR");
}

static bool nk_iso_component(const char *name, size_t len) {
    if (!len || (len == 1 && name[0] == '.') || (len == 2 && !memcmp(name, "..", 2))) return false;
    for (size_t i = 0; i < len;) {
        const unsigned char *p = (const unsigned char *)name + i;
        size_t n = nk_utf8_char_len(p, len - i, NK_UTF8_REJECT_C1);
        if (!n || *p < 32 || *p == 127 || *p == '/' || *p == '\\' || *p == ':') return false;
        i += n;
    }
    return true;
}

static bool nk_iso_joliet_name(const uint8_t *p, size_t bytes, char *out, size_t cap) {
    size_t len = 0;
    if (bytes % 2) return false;
    for (size_t i = 0; i < bytes; i += 2) {
        uint32_t c = ((uint32_t)p[i] << 8) | p[i + 1];
        if (c >= 0xd800 && c <= 0xdbff) {
            i += 2;
            if (i == bytes) return false;
            uint32_t low = ((uint32_t)p[i] << 8) | p[i + 1];
            if (low < 0xdc00 || low > 0xdfff) return false;
            c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        } else if (c >= 0xdc00 && c <= 0xdfff) {
            return false;
        }
        if (c == 0xfffe || c == 0xffff || c == '*' || c == '?') return false;
        size_t n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (n >= cap - len) return false;
        for (size_t j = n - 1; j; j--) {
            out[len + j] = (char)(0x80 | (c & 63));
            c >>= 6;
        }
        out[len] = (char)(c | (n == 1 ? 0 : n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0));
        len += n;
    }
    len = nk_iso_name_without_version(out, len);
    if (len && out[len - 1] == '.') len--;
    out[len] = '\0';
    return nk_iso_component(out, len);
}

typedef struct {
    char name[256];
    size_t len;
    bool more_name, link, more_link, more_component;
    bool bad_name; /* the long name can't be used: len is 0 and the plain name stands */
} NkIsoRockRidge;

/* RRIP SL describes a link, never a string to resolve. Validate both the
 * continuation of a component and the continuation of the field itself. */
static bool nk_iso_sl(const uint8_t *p, size_t len, NkIsoRockRidge *rr) {
    if (len < 7 || p[4] > 1 || (rr->link && !rr->more_link)) return false;
    rr->link = true;
    rr->more_link = p[4] != 0;
    for (size_t i = 5; i < len;) {
        if (len - i < 2) return false;
        unsigned flag = p[i], n = p[i + 1];
        i += 2;
        if (n > len - i) return false;
        if (flag <= 1) {
            if (!n || memchr(p + i, 0, n) || memchr(p + i, '/', n)) return false;
        } else if (rr->more_component || n || (flag & (flag - 1)) || flag > 32) {
            return false;
        }
        rr->more_component = flag == 1;
        i += n;
    }
    return !rr->more_component || rr->more_link;
}

typedef struct {
    uint64_t start;
    uint32_t size;
} NkIsoContinuation;

static bool nk_iso_susp_indicator(const uint8_t *p, size_t size) {
    return size >= 7 && !memcmp(p, "SP\x07\x01\xbe\xef", 6);
}

/* Charge each SUSP continuation at least one sector of the directory budget.
 * This bounds both seeks and total bytes, even for many tiny, disjoint areas
 * in a single sector. The sorted ranges retain byte-granular cycle detection. */
static bool nk_iso_susp(NkIsoReader *reader, const uint8_t *data, uint32_t size,
                        bool dot, NkIsoRockRidge *rr) {
    NkIsoContinuation seen[NK_ISO_MAX_DIR_BYTES / SECTOR_SIZE];
    uint64_t remaining = reader->file_size < NK_ISO_MAX_DIR_BYTES ? reader->file_size : NK_ISO_MAX_DIR_BYTES;
    uint8_t *area = NULL;
    uint32_t capacity = 0;
    size_t count = 0;
    const char *error = "ISO_MALFORMED_SUSP";
    for (;;) {
        NkIsoContinuation next = {0};
        for (uint32_t pos = 0; pos < size;) {
            const uint8_t *p = data + pos;
            uint32_t left = size - pos;
            if (left == 1 && !p[0]) break; /* alignment byte */
            if (left < 4 || p[2] < 4 || p[2] > left) goto fail;
            unsigned n = p[2];
            pos += n;
            if (!memcmp(p, "ST", 2)) {
                if (p[3] != 1 || n != 4) goto fail;
                break;
            } else if (!memcmp(p, "SP", 2)) {
                if (!dot || !nk_iso_susp_indicator(p, n)) goto fail;
            } else if (!memcmp(p, "ER", 2)) {
                if (n < 8 || p[3] != 1 || 8u + p[4] + p[5] + p[6] != n) goto fail;
            } else if (!memcmp(p, "CE", 2)) {
                if (next.size || n != 28 || p[3] != 1) goto fail;
                for (int j = 4; j < 28; j += 8)
                    if (read_le32(p + j) != read_be32(p + j + 4)) goto fail;
                uint32_t offset = read_le32(p + 12);
                next.start = (uint64_t)read_le32(p + 4) * SECTOR_SIZE + offset;
                next.size = read_le32(p + 20);
                if (offset >= SECTOR_SIZE || !next.size || next.start > reader->file_size ||
                    next.size > reader->file_size - next.start) {
                    error = "ISO_CE_RANGE";
                    goto fail;
                }
            } else if (!memcmp(p, "NM", 2)) {
                if (n < 5 || p[3] != 1) goto fail;
                if (dot && (p[4] == 2 || p[4] == 4) && n == 5) continue;
                if (p[4] > 1 || n == 5 || ((rr->len || rr->bad_name) && !rr->more_name)) goto fail;
                rr->more_name = p[4] != 0;
                /* A name that is too long is dropped, never cut. The walk goes on, because an SL
                 * field that makes the entry a link can still follow. */
                if (n - 5 >= sizeof(rr->name) - rr->len) rr->bad_name = true;
                if (rr->bad_name) {
                    rr->len = 0;
                    continue;
                }
                memcpy(rr->name + rr->len, p + 5, n - 5);
                rr->len += n - 5;
            } else if (!memcmp(p, "SL", 2)) {
                if (dot || p[3] != 1 || !nk_iso_sl(p, n, rr)) goto fail;
            }
        }
        if (!next.size) break;
        size_t lo = 0, hi = count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (seen[mid].start < next.start) lo = mid + 1;
            else hi = mid;
        }
        if ((lo && seen[lo - 1].start + seen[lo - 1].size > next.start) ||
            (lo < count && next.start + next.size > seen[lo].start)) {
            error = "ISO_CE_CYCLE";
            goto fail;
        }
        uint32_t charge = next.size < SECTOR_SIZE ? SECTOR_SIZE : next.size;
        if (charge > remaining) {
            error = "ISO_SUSP_CHAIN_TOO_LONG";
            goto fail;
        }
        remaining -= charge;
        if (lo < count) memmove(seen + lo + 1, seen + lo, (count - lo) * sizeof(*seen));
        seen[lo] = next;
        count++;
        if (next.size > capacity) {
            free(area);
            capacity = charge;
            area = malloc(capacity);
            if (!area) {
                error = "ISO_NO_MEMORY";
                goto fail;
            }
        }
        if (nk_iso_fseek64(reader->f, (int64_t)next.start, SEEK_SET) ||
            fread(area, 1, next.size, reader->f) != next.size) {
            error = "ISO_CE_READ";
            goto fail;
        }
        data = area;
        size = next.size;
    }
    if (rr->more_name || rr->more_link) goto fail;
    /* A name no path may hold (a separator, a zero byte, "..") is dropped whole, never cleaned. */
    if (rr->len && !nk_iso_component(rr->name, rr->len)) {
        rr->bad_name = true;
        rr->len = 0;
    }
    free(area);
    return true;
fail:
    free(area);
    return nk_iso_refuse(error);
}
#endif

static bool nk_iso_name_matches(const char *token, const uint8_t *name_bytes, uint8_t name_len) {
    if (!token || !name_bytes || name_len == 0) return false;

    size_t comp_len = nk_iso_name_without_version((const char *)name_bytes, name_len);
    size_t tok_len = nk_iso_name_without_version(token, strlen(token));

    if (tok_len == comp_len && strncasecmp(token, (const char *)name_bytes, comp_len) == 0) {
        return true;
    }

    if (comp_len == tok_len + 1 && name_bytes[tok_len] == '.' &&
        strncasecmp(token, (const char *)name_bytes, tok_len) == 0) {
        return true;
    }

    if (tok_len == comp_len + 1 && token[comp_len] == '.' &&
        strncasecmp(token, (const char *)name_bytes, comp_len) == 0) {
        return true;
    }

    return false;
}

/* Reads one whole directory extent into *out_buf, which the caller frees. An empty or oversized
 * extent, one that leaves the image and one that cannot be read are NK_ERROR_INVALID_ISO. */
static NkResult nk_iso_read_directory(NkIsoReader *reader, uint32_t dir_lba, uint32_t dir_size,
                                      uint8_t **out_buf) {
    *out_buf = NULL;
    if (!reader || dir_size == 0 || dir_size > NK_ISO_MAX_DIR_BYTES) {
        return NK_ERROR_INVALID_ISO;
    }

    uint64_t offset = (uint64_t)dir_lba * SECTOR_SIZE;
    if (offset > reader->file_size || (uint64_t)dir_size > reader->file_size - offset) {
        return NK_ERROR_INVALID_ISO;
    }

    uint8_t *buf = (uint8_t *)malloc(dir_size);
    if (!buf) return NK_ERROR_OUT_OF_MEMORY;

    reader->directory_bytes_read += dir_size;
    if (nk_iso_reader_read(reader, dir_lba, 0, buf, dir_size) != (int)dir_size) {
        free(buf);
        return NK_ERROR_INVALID_ISO;
    }
    *out_buf = buf;
    return NK_OK;
}

/* One directory search, by the rule _lookup_iso_file_detail in
 * tools/nk_core/iso_inspect.py follows with skip_outside, as the non-retail
 * identity reads EBOOT.BIN and BOOT.BIN in both tiers (tests/test_iso_parity.py
 * keeps the two in step; the tool's other lookups refuse a record of the name
 * outside the image, as they always did):
 * - A directory whose bytes cannot be read, or that holds a record whose length
 *   or name runs past it, is NK_ERROR_INVALID_ISO: a damaged directory is not
 *   reported as one without the wanted name.
 * - Records are read in their order. Only a record with the wanted name has its
 *   location read: when its both-endian copies (ECMA-119 7.3.3) disagree the
 *   search is NK_ERROR_INVALID_ISO; when its extent leaves the image it is
 *   passed over (*out_outside is set) and the search goes on to a later record
 *   of the name.
 * - The first record of the name inside the image is the result. */
static NkResult nk_iso_find_in_records(const uint8_t *buf, uint32_t dir_size,
                                       uint64_t file_size, const char *token,
                                       uint32_t *out_lba, uint32_t *out_size,
                                       bool *out_is_dir, bool *out_outside) {
    NkResult result = NK_ERROR_FILE_NOT_FOUND;
    size_t pos = 0;
    while (pos < dir_size) {
        uint8_t rec_len = buf[pos];
        if (rec_len == 0) {
            pos = ((pos / SECTOR_SIZE) + 1u) * SECTOR_SIZE;
            continue;
        }
        if (rec_len < 34u || rec_len > dir_size - pos || (pos % SECTOR_SIZE) + rec_len > SECTOR_SIZE) {
            result = NK_ERROR_INVALID_ISO;
            break;
        }
        uint8_t name_len = buf[pos + 32];
        if (name_len == 0 || 33u + name_len > rec_len) {
            result = NK_ERROR_INVALID_ISO;
            break;
        }

        /* Skip '.' (0) and '..' (1) */
        const uint8_t *name_bytes = &buf[pos + 33];
        if (name_len == 1 && (name_bytes[0] == 0 || name_bytes[0] == 1)) {
            pos += rec_len;
            continue;
        }

        if (!nk_iso_name_matches(token, name_bytes, name_len)) {
            pos += rec_len;
            continue;
        }

        uint32_t ext_lba_le = read_le32(&buf[pos + 2]);
        uint32_t ext_lba_be = read_be32(&buf[pos + 6]);
        uint32_t ext_sz_le = read_le32(&buf[pos + 10]);
        uint32_t ext_sz_be = read_be32(&buf[pos + 14]);

        if (ext_lba_le != ext_lba_be || ext_sz_le != ext_sz_be) {
            result = NK_ERROR_INVALID_ISO;
            break;
        }

        uint64_t ext_off = (uint64_t)ext_lba_le * SECTOR_SIZE;
        if (ext_off > file_size || (uint64_t)ext_sz_le > file_size - ext_off) {
            if (out_outside) *out_outside = true;
            pos += rec_len;
            continue;
        }

        if (out_lba) *out_lba = ext_lba_le;
        if (out_size) *out_size = ext_sz_le;
        if (out_is_dir) *out_is_dir = (buf[pos + 25] & 0x02u) != 0;
        result = NK_OK;
        break;
    }

    return result;
}

/* nk_iso_find_in_records over a directory extent read from the disc. */
static NkResult nk_iso_find_in_dir(NkIsoReader *reader, uint32_t dir_lba, uint32_t dir_size,
                                   const char *token, uint32_t *out_lba, uint32_t *out_size,
                                   bool *out_is_dir, bool *out_outside) {
    uint8_t *buf = NULL;
    NkResult result = nk_iso_read_directory(reader, dir_lba, dir_size, &buf);
    if (result != NK_OK) return result;
    result = nk_iso_find_in_records(buf, dir_size, reader->file_size, token, out_lba, out_size,
                                    out_is_dir, out_outside);
    free(buf);
    return result;
}

/* nk_iso_reader_lookup with the reason for a failure: NK_ERROR_GENERIC for a
 * path refused before the disc is read (too long, or a ".." component),
 * NK_ERROR_FILE_NOT_FOUND when a component is not on the disc or an
 * intermediate component is a file, NK_ERROR_INVALID_ISO for a damaged
 * directory or a path deeper than NK_ISO_MAX_DEPTH. *out_outside (optional) is
 * set when a record of the last component's name was passed over because its
 * extent leaves the image (nk_iso_find_in_dir). */
static NkResult nk_iso_reader_resolve_detail(NkIsoReader *reader, const char *path,
                                             uint32_t *out_lba, uint32_t *out_size,
                                             bool *out_is_dir, bool *out_outside) {
    if (out_outside) *out_outside = false;
    if (!reader || !path) return NK_ERROR_GENERIC;

    while (*path == '/' || *path == '\\') path++;

    if (*path == '\0') {
        if (out_lba) *out_lba = reader->root_lba;
        if (out_size) *out_size = reader->root_size;
        if (out_is_dir) *out_is_dir = true;
        return NK_OK;
    }

    /* A path longer than the buffer is refused, never cut: a cut last
     * component could name a different entry (ABC beside ABCDEF). */
    char path_copy[NK_ISO_LOOKUP_MAX_PATH_BYTES];
    int path_written = snprintf(path_copy, sizeof(path_copy), "%s", path);
    if (path_written < 0 || (size_t)path_written >= sizeof(path_copy)) return NK_ERROR_GENERIC;

    char *saveptr = NULL;
    char *token = strtok_r(path_copy, "/\\", &saveptr);
    if (!token) {
        if (out_lba) *out_lba = reader->root_lba;
        if (out_size) *out_size = reader->root_size;
        if (out_is_dir) *out_is_dir = true;
        return NK_OK;
    }

    uint32_t cur_lba = reader->root_lba;
    uint32_t cur_size = reader->root_size;
    int depth = 0;

    while (token != NULL) {
        if (++depth > NK_ISO_MAX_DEPTH) {
            return NK_ERROR_INVALID_ISO;
        }

        if (strcmp(token, ".") == 0) {
            token = strtok_r(NULL, "/\\", &saveptr);
            continue;
        }
        if (strcmp(token, "..") == 0) {
            return NK_ERROR_GENERIC;
        }

        char *next_token = strtok_r(NULL, "/\\", &saveptr);
        bool is_last = (next_token == NULL);

        uint32_t entry_lba = 0;
        uint32_t entry_size = 0;
        bool entry_is_dir = false;

        NkResult found = nk_iso_find_in_dir(reader, cur_lba, cur_size, token, &entry_lba,
                                            &entry_size, &entry_is_dir,
                                            is_last ? out_outside : NULL);
        if (found != NK_OK) return found;

        if (is_last) {
            if (out_lba) *out_lba = entry_lba;
            if (out_size) *out_size = entry_size;
            if (out_is_dir) *out_is_dir = entry_is_dir;
            return NK_OK;
        }

        if (!entry_is_dir) {
            return NK_ERROR_FILE_NOT_FOUND;
        }

        cur_lba = entry_lba;
        cur_size = entry_size;
        token = next_token;
    }

    /* A path that ends in "." components resolves to nothing, as before. */
    return NK_ERROR_FILE_NOT_FOUND;
}

static NkResult nk_iso_reader_resolve(NkIsoReader *reader, const char *path, uint32_t *out_lba,
                                      uint32_t *out_size, bool *out_is_dir) {
    return nk_iso_reader_resolve_detail(reader, path, out_lba, out_size, out_is_dir, NULL);
}

int nk_iso_reader_lookup(NkIsoReader *reader, const char *path, uint32_t *out_lba, uint32_t *out_size, bool *out_is_dir) {
    return nk_iso_reader_resolve(reader, path, out_lba, out_size, out_is_dir) == NK_OK ? 0 : -1;
}

/* One record of a directory, as recorded: the identifier's bytes and the extent. */
typedef struct {
    const uint8_t *name;
    uint8_t name_len;
    uint8_t flags;
    uint32_t lba;
    uint32_t size;
} NkIsoDirRecord;

/* Returns false to stop the listing. */
typedef bool (*NkIsoDirRecordCallback)(const NkIsoDirRecord *record, void *userdata);

/* Reports the records of the directory held in buf, in their order, after "." and "..".
 * Returns 1 when every record was reported and 0 when the callback stopped the listing. A
 * record whose length or name runs past the directory, whose both-endian copies disagree, or
 * whose extent leaves the image makes the listing fail with -1, as the stager's walk does
 * (nk_iso_stage_directory_records): skipping it would drop a member from a listing reported as
 * complete. The records before it have been reported by then. */
static int nk_iso_scan_records(const uint8_t *buf, uint32_t dir_size, uint64_t file_size,
                               NkIsoDirRecordCallback callback, void *userdata) {
    size_t pos = 0;

    while (pos < dir_size) {
        uint8_t rec_len = buf[pos];
        if (rec_len == 0) {
            pos = ((pos / SECTOR_SIZE) + 1u) * SECTOR_SIZE;
            continue;
        }
        if (rec_len < 34u || rec_len > dir_size - pos || (pos % SECTOR_SIZE) + rec_len > SECTOR_SIZE) {
            return -1;
        }
        uint8_t name_len = buf[pos + 32];
        if (name_len == 0 || 33u + name_len > rec_len) return -1;

        /* Skip '.' (0) and '..' (1) */
        const uint8_t *name_bytes = &buf[pos + 33];
        if (name_len == 1 && (name_bytes[0] == 0 || name_bytes[0] == 1)) {
            pos += rec_len;
            continue;
        }

        uint32_t ext_lba_le = read_le32(&buf[pos + 2]);
        uint32_t ext_lba_be = read_be32(&buf[pos + 6]);
        uint32_t ext_sz_le = read_le32(&buf[pos + 10]);
        uint32_t ext_sz_be = read_be32(&buf[pos + 14]);
        if (ext_lba_le != ext_lba_be || ext_sz_le != ext_sz_be) return -1;

        uint64_t ext_off = (uint64_t)ext_lba_le * SECTOR_SIZE;
        if (ext_off > file_size || (uint64_t)ext_sz_le > file_size - ext_off) return -1;

        NkIsoDirRecord record;
        record.name = name_bytes;
        record.name_len = name_len;
        record.flags = buf[pos + 25];
        record.lba = ext_lba_le;
        record.size = ext_sz_le;
        if (!callback(&record, userdata)) return 0;

        pos += rec_len;
    }
    return 1;
}

/* The listing entry of a record. False for a name that, without its version and separator dot,
 * is empty, "." or "..", or that holds a NUL or a path separator. */
static bool nk_iso_entry_from_record(const NkIsoDirRecord *record, NkIsoDirEntry *out_entry) {
    memset(out_entry, 0, sizeof(*out_entry));
    size_t comp_len = nk_iso_name_without_version((const char *)record->name, record->name_len);
    if (comp_len > 0 && record->name[comp_len - 1] == '.') {
        comp_len--;
    }
    if (comp_len == 0 ||
        (comp_len == 1 && record->name[0] == '.') ||
        (comp_len == 2 && record->name[0] == '.' && record->name[1] == '.')) {
        return false;
    }
    for (size_t c = 0; c < comp_len; c++) {
        if (record->name[c] == '\0' || record->name[c] == '/' || record->name[c] == '\\') {
            return false;
        }
    }
    if (comp_len >= sizeof(out_entry->name)) {
        comp_len = sizeof(out_entry->name) - 1;
    }
    memcpy(out_entry->name, record->name, comp_len);
    out_entry->name[comp_len] = '\0';
    out_entry->lba = record->lba;
    out_entry->is_directory = (record->flags & 0x02u) != 0;
    out_entry->size = out_entry->is_directory ? 0 : record->size;
    out_entry->multi_extent = (record->flags & 0x80u) != 0;
    return true;
}

typedef struct {
    uint32_t remaining;  /* records still to pass over before the wanted one */
    NkIsoDirEntry *out_entry;
    int result;          /* nk_iso_reader_list's result once the wanted record is reached */
} NkIsoListIndex;

static bool nk_iso_list_index_record(const NkIsoDirRecord *record, void *userdata) {
    NkIsoListIndex *wanted = (NkIsoListIndex *)userdata;
    if (wanted->remaining != 0) {
        wanted->remaining--;
        return true;
    }
    wanted->result = nk_iso_entry_from_record(record, wanted->out_entry) ? 1 : -1;
    return false;
}

int nk_iso_reader_list(NkIsoReader *reader, const char *dir_path, uint32_t index, NkIsoDirEntry *out_entry) {
    if (!reader || !reader->f || !out_entry) return -1;

    uint32_t dir_lba = reader->root_lba;
    uint32_t dir_size = reader->root_size;

    if (dir_path) {
        while (*dir_path == '/' || *dir_path == '\\') dir_path++;
        if (*dir_path != '\0') {
            bool is_dir = false;
            if (nk_iso_reader_lookup(reader, dir_path, &dir_lba, &dir_size, &is_dir) != 0 || !is_dir) {
                return -1;
            }
        }
    }

    uint8_t *buf = NULL;
    if (nk_iso_read_directory(reader, dir_lba, dir_size, &buf) != NK_OK) return -1;
    NkIsoListIndex wanted = { index, out_entry, 0 };
    int scanned = nk_iso_scan_records(buf, dir_size, reader->file_size,
                                      nk_iso_list_index_record, &wanted);
    free(buf);
    return scanned < 0 ? -1 : wanted.result;
}

/* The directories above a module root: the disc root and PSP_GAME. */
#define NK_ISO_MODULE_PATH_ABOVE_ROOT 2u

typedef struct {
    NkIsoReader *reader;
    NkIsoModuleWalkCallback callback;
    void *userdata;
    size_t directories_visited;
    /* The LBA of the disc root, of PSP_GAME, and from the module root down of each directory
     * to the one being walked. A directory that names one of them is a cycle. */
    uint32_t path_lbas[NK_ISO_MODULE_PATH_ABOVE_ROOT + NK_ISO_MODULE_TREE_MAX_DEPTH + 1u];
} NkIsoModuleWalkContext;

/* One directory of the walk while its records are reported. */
typedef struct {
    NkIsoModuleWalkContext *context;
    const char *directory;
    const uint8_t *records;
    uint32_t records_size;
    unsigned depth;
    NkIsoModuleWalkStatus status;
} NkIsoModuleWalkLevel;

static bool nk_iso_module_name_equals(const char *left, const char *right) {
    while (*left && *right) {
        if (tolower((unsigned char)*left) != tolower((unsigned char)*right)) {
            return false;
        }
        left++;
        right++;
    }
    return *left == *right;
}

static NkIsoModuleWalkStatus nk_iso_walk_module_directory(
    NkIsoModuleWalkContext *context, const char *directory, uint32_t lba, uint32_t size,
    unsigned depth);

static bool nk_iso_walk_module_record(const NkIsoDirRecord *record, void *userdata) {
    NkIsoModuleWalkLevel *level = (NkIsoModuleWalkLevel *)userdata;
    NkIsoModuleWalkContext *context = level->context;
    NkIsoDirEntry entry;
    if (!nk_iso_entry_from_record(record, &entry)) {
        level->status = NK_ISO_MODULE_WALK_INVALID_TREE;
        return false;
    }
    if (entry.is_directory) {
        if (nk_iso_module_name_equals(entry.name, "KMODULE")) return true;
        if (level->depth >= NK_ISO_MODULE_TREE_MAX_DEPTH) return true;
        char child_path[NK_ISO_MODULE_TREE_MAX_PATH_BYTES];
        context->directories_visited++;
        if (context->directories_visited > NK_ISO_MODULE_TREE_MAX_DIRECTORIES) {
            level->status = NK_ISO_MODULE_WALK_DIRECTORY_LIMIT;
            return false;
        }
        int written = snprintf(child_path, sizeof(child_path), "%s/%s",
                               level->directory, entry.name);
        if (written < 0 || (size_t)written >= sizeof(child_path)) {
            level->status = NK_ISO_MODULE_WALK_PATH_LIMIT;
            return false;
        }
        /* The directory a path names is the first record of its name inside the image, as a
         * lookup of child_path resolves it, which need not be this record. */
        uint32_t child_lba = 0, child_size = 0;
        bool child_is_directory = false;
        if (nk_iso_find_in_records(level->records, level->records_size,
                                   context->reader->file_size, entry.name, &child_lba,
                                   &child_size, &child_is_directory, NULL) != NK_OK ||
            !child_is_directory) {
            level->status = NK_ISO_MODULE_WALK_INVALID_TREE;
            return false;
        }
        for (unsigned above = 0; above <= NK_ISO_MODULE_PATH_ABOVE_ROOT + level->depth; above++) {
            if (context->path_lbas[above] == child_lba) {
                level->status = NK_ISO_MODULE_WALK_INVALID_TREE;
                return false;
            }
        }
        level->status = nk_iso_walk_module_directory(context, child_path, child_lba,
                                                     child_size, level->depth + 1u);
        return level->status == NK_ISO_MODULE_WALK_OK;
    }
    char member_path[NK_ISO_MODULE_TREE_MAX_PATH_BYTES];
    int written = snprintf(member_path, sizeof(member_path), "%s/%s",
                           level->directory, entry.name);
    if (written < 0 || (size_t)written >= sizeof(member_path)) {
        level->status = NK_ISO_MODULE_WALK_PATH_LIMIT;
        return false;
    }
    if (!context->callback(member_path, &entry, context->userdata)) {
        level->status = NK_ISO_MODULE_WALK_CALLBACK_STOPPED;
        return false;
    }
    return true;
}

/* Walks the directory at one extent. The extent is read once and its records are reported in
 * one pass; a listing by index would read it again for every record. */
static NkIsoModuleWalkStatus nk_iso_walk_module_directory(
    NkIsoModuleWalkContext *context, const char *directory, uint32_t lba, uint32_t size,
    unsigned depth) {
    uint8_t *records = NULL;
    if (nk_iso_read_directory(context->reader, lba, size, &records) != NK_OK) {
        return NK_ISO_MODULE_WALK_INVALID_TREE;
    }
    context->path_lbas[NK_ISO_MODULE_PATH_ABOVE_ROOT + depth] = lba;
    NkIsoModuleWalkLevel level = {
        context, directory, records, size, depth, NK_ISO_MODULE_WALK_OK
    };
    int scanned = nk_iso_scan_records(records, size, context->reader->file_size,
                                      nk_iso_walk_module_record, &level);
    free(records);
    if (scanned < 0) return NK_ISO_MODULE_WALK_INVALID_TREE;
    return level.status;
}

/* Which of a directory's records carry the wanted names, and whether each is a directory. */
typedef struct {
    const char *const *names;
    size_t count;
    bool *found;
    bool *is_directory;
    bool valid;
} NkIsoModuleNameSearch;

static bool nk_iso_module_name_record(const NkIsoDirRecord *record, void *userdata) {
    NkIsoModuleNameSearch *search = (NkIsoModuleNameSearch *)userdata;
    NkIsoDirEntry entry;
    if (!nk_iso_entry_from_record(record, &entry)) {
        search->valid = false;
        return false;
    }
    for (size_t i = 0; i < search->count; i++) {
        if (!nk_iso_module_name_equals(entry.name, search->names[i])) continue;
        if (search->found[i]) {
            search->valid = false;
            return false;
        }
        search->found[i] = true;
        search->is_directory[i] = entry.is_directory;
    }
    return true;
}

/* Reads one directory once and notes which of `names` it holds. False for a damaged directory
 * or a name that occurs twice. */
static bool nk_iso_module_find_names(NkIsoReader *reader, uint32_t lba, uint32_t size,
                                     const char *const *names, size_t count, bool *found,
                                     bool *is_directory) {
    uint8_t *records = NULL;
    if (nk_iso_read_directory(reader, lba, size, &records) != NK_OK) return false;
    NkIsoModuleNameSearch search = { names, count, found, is_directory, true };
    int scanned = nk_iso_scan_records(records, size, reader->file_size,
                                      nk_iso_module_name_record, &search);
    free(records);
    return scanned >= 0 && search.valid;
}

NkIsoModuleWalkStatus nk_iso_reader_walk_module_tree(
    NkIsoReader *reader, NkIsoModuleWalkCallback callback, void *userdata) {
    static const char *const roots[] = {
        "PSP_GAME/SYSDIR", "PSP_GAME/USRDIR"
    };
    static const char *const root_names[] = { "SYSDIR", "USRDIR" };
    static const char *const psp_game_name[] = { "PSP_GAME" };
    NkIsoModuleWalkContext context;
    bool psp_game_found = false;
    bool psp_game_is_directory = false;
    bool root_found[sizeof(root_names) / sizeof(root_names[0])] = { false };
    bool root_is_directory[sizeof(root_names) / sizeof(root_names[0])] = { false };
    if (!reader || !callback) return NK_ISO_MODULE_WALK_INVALID_ARGUMENT;
    memset(&context, 0, sizeof(context));
    context.reader = reader;
    context.callback = callback;
    context.userdata = userdata;

    /* Validate the complete parent extents before deciding that either
     * optional module root is absent. A lookup that stops at the matching
     * record alone can hide a malformed record later in the directory. */
    if (!nk_iso_module_find_names(reader, reader->root_lba, reader->root_size, psp_game_name, 1,
                                  &psp_game_found, &psp_game_is_directory)) {
        return NK_ISO_MODULE_WALK_INVALID_TREE;
    }
    if (!psp_game_found || !psp_game_is_directory) return NK_ISO_MODULE_WALK_OK;

    uint32_t psp_game_lba = 0, psp_game_size = 0;
    bool psp_game_resolves_to_directory = false;
    if (nk_iso_reader_lookup(reader, psp_game_name[0], &psp_game_lba, &psp_game_size,
                             &psp_game_resolves_to_directory) != 0 ||
        !psp_game_resolves_to_directory ||
        !nk_iso_module_find_names(reader, psp_game_lba, psp_game_size, root_names,
                                  sizeof(root_names) / sizeof(root_names[0]), root_found,
                                  root_is_directory)) {
        return NK_ISO_MODULE_WALK_INVALID_TREE;
    }
    context.path_lbas[0] = reader->root_lba;
    context.path_lbas[1] = psp_game_lba;

    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        uint32_t lba = 0, size = 0;
        bool is_directory = false;
        if (!root_found[i]) continue;
        if (!root_is_directory[i] ||
            nk_iso_reader_lookup(reader, roots[i], &lba, &size, &is_directory) != 0 ||
            !is_directory || size == 0) {
            return NK_ISO_MODULE_WALK_INVALID_TREE;
        }
        /* A module root that names a directory above it is a cycle before it is listed. */
        if (lba == context.path_lbas[0] || lba == context.path_lbas[1]) {
            return NK_ISO_MODULE_WALK_INVALID_TREE;
        }
        context.directories_visited++;
        if (context.directories_visited > NK_ISO_MODULE_TREE_MAX_DIRECTORIES) {
            return NK_ISO_MODULE_WALK_DIRECTORY_LIMIT;
        }
        NkIsoModuleWalkStatus status = nk_iso_walk_module_directory(
            &context, roots[i], lba, size, 0);
        if (status != NK_ISO_MODULE_WALK_OK) return status;
    }
    return NK_ISO_MODULE_WALK_OK;
}

#define SFO_FMT_UTF8_SPECIAL 0x0004u
#define SFO_FMT_UTF8         0x0204u
#define SFO_FMT_UINT32       0x0404u

static bool sfo_key_is_identity(const char *key) {
    return strcmp(key, "DISC_ID") == 0
        || strcmp(key, "TITLE") == 0
        || strcmp(key, "DISC_VERSION") == 0;
}

/* The UTF-8 sequence at data[index] (Unicode table 3-7). Returns the bytes it spans
 * and sets *valid. An ill-formed sequence spans its maximal subpart: the lead byte
 * and the continuation bytes that were still acceptable, at least one byte. That is
 * the unit one U+FFFD replaces, as Python's decoder does. */
static size_t sfo_utf8_sequence(const uint8_t *data, size_t size, size_t index, bool *valid) {
    uint8_t first = data[index];
    uint8_t low = 0x80u;
    uint8_t high = 0xbfu;
    size_t needed;
    *valid = false;
    if (first <= 0x7fu) {
        *valid = true;
        return 1;
    }
    if (first >= 0xc2u && first <= 0xdfu) {
        needed = 1;
    } else if (first >= 0xe0u && first <= 0xefu) {
        needed = 2;
        if (first == 0xe0u) low = 0xa0u;
        if (first == 0xedu) high = 0x9fu;
    } else if (first >= 0xf0u && first <= 0xf4u) {
        needed = 3;
        if (first == 0xf0u) low = 0x90u;
        if (first == 0xf4u) high = 0x8fu;
    } else {
        return 1;
    }
    size_t taken = 1;
    for (size_t step = 0; step < needed; step++) {
        if (index + taken >= size) return taken;
        uint8_t next = data[index + taken];
        if (next < (step == 0 ? low : 0x80u) || next > (step == 0 ? high : 0xbfu)) return taken;
        taken++;
    }
    *valid = true;
    return taken;
}

static bool sfo_utf8_valid(const uint8_t *data, size_t size) {
    size_t index = 0;
    while (index < size) {
        bool valid;
        index += sfo_utf8_sequence(data, size, index, &valid);
        if (!valid) return false;
    }
    return true;
}

/* Copies a display string as UTF-8, each ill-formed subsequence replaced by U+FFFD.
 * False when the result and its NUL do not fit in dest_size bytes. */
static bool sfo_utf8_display_copy(const uint8_t *data, size_t size, char *dest,
                                  size_t dest_size) {
    static const uint8_t replacement[3] = { 0xefu, 0xbfu, 0xbdu };
    size_t out = 0;
    size_t index = 0;
    while (index < size) {
        bool valid;
        size_t span = sfo_utf8_sequence(data, size, index, &valid);
        const uint8_t *bytes = valid ? data + index : replacement;
        size_t count = valid ? span : sizeof(replacement);
        if (count >= dest_size - out) return false;
        memcpy(dest + out, bytes, count);
        out += count;
        index += span;
    }
    dest[out] = '\0';
    return true;
}

static bool sfo_disc_id_valid(const char *value) {
    if (!value) return false;
    size_t count = 0;
    for (size_t index = 0; value[index] != '\0'; index++) {
        unsigned char c = (unsigned char)value[index];
        if (c == '-' || c == '_' || c == ' ') continue;
        if (count >= 9) return false;
        if (count < 4 &&
            !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return false;
        if (count >= 4 && !(c >= '0' && c <= '9')) return false;
        count++;
    }
    return count == 9;
}

static void sfo_copy_disc_id(char *dest, size_t dest_size, const char *value) {
    size_t output = 0;
    for (size_t index = 0; value[index] != '\0' && output + 1 < dest_size; index++) {
        unsigned char c = (unsigned char)value[index];
        if (c == '-' || c == '_' || c == ' ') continue;
        dest[output++] = (char)(c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c);
    }
    dest[output] = '\0';
}

#ifndef NK_ISO_NO_PLAYER_EXTRAS
/* A normalised nine-character ID that is its own library key: a retail ID
 * (U[CL] or NP plus two letters, then five digits; RETAIL_DISC_ID in
 * tools/nk_core/synthetic_disc_ids.py) or one of the project's synthetic TEST
 * IDs. Any other ID belongs to a non-retail disc, keyed by its contents
 * (disc_id_library_key in tools/nk_core/iso_inspect.py). */
bool nk_disc_id_keyed_as_is(const char *id) {
    if (!id || strlen(id) != 9u || !sfo_disc_id_valid(id)) return false;
    for (size_t i = 0; i < 4u; i++) {
        if (id[i] < 'A' || id[i] > 'Z') return false;
    }
    return (id[0] == 'U' && (id[1] == 'C' || id[1] == 'L')) ||
           (id[0] == 'N' && id[1] == 'P') || memcmp(id, "TEST", 4) == 0;
}

void nk_non_retail_disc_key(const uint8_t digest[32], char out_key[10]) {
    uint64_t value = 0;
    for (size_t i = 0; i < 8u; i++) value = (value << 8) | digest[i];
    value %= (uint64_t)26u * 26u * 26u * 100000u;
    uint32_t digits = (uint32_t)(value % 100000u);
    uint32_t letters = (uint32_t)(value / 100000u);
    out_key[0] = NK_NON_RETAIL_KEY_PREFIX;
    out_key[1] = (char)('A' + letters / 676u);
    out_key[2] = (char)('A' + (letters / 26u) % 26u);
    out_key[3] = (char)('A' + letters % 26u);
    for (int i = 8; i >= 4; i--) {
        out_key[i] = (char)('0' + digits % 10u);
        digits /= 10u;
    }
    out_key[9] = '\0';
}

bool nk_disc_id_is_non_retail_key(const char *disc_id) {
    if (!disc_id || strlen(disc_id) != 9u || disc_id[0] != NK_NON_RETAIL_KEY_PREFIX) {
        return false;
    }
    for (size_t i = 1; i < 9u; i++) {
        char c = disc_id[i];
        if (i < 4u ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) return false;
    }
    return true;
}

#endif

/* PS3 release identifiers from hrydgard/ppsspp g_HDRemasters at
 * 0dfe44b313d0b2c54d5ec82a7502b4b6492f6910. Only Sora shares IDs with PSP releases. */
const char *nk_iso_hd_candidate(const char *id, const char **marker) {
    static const struct { const char *id, *umd; } discs[] = {
        {"NPJB40001", NULL}, {"NPJB40002", NULL}, {"NPJB40003", NULL},
        {"ULJM05170", "ULJM-05170|55C069C631B22685|0001|G"},
        {"ULJM05277", "ULJM-05277|0E8D71AFAA4F62D8|0001|G"},
        {"ULJM05353", "ULJM-05353|0061DA67EBD6B9C6|0001|G"},
    };
    for (unsigned i = 0; i < sizeof discs / sizeof discs[0]; i++) {
        if (strcmp(id, discs[i].id)) continue;
        if (marker) *marker = discs[i].umd;
        return discs[i].id;
    }
    return NULL;
}

bool nk_iso_parse_sfo_buffer(const uint8_t *sfo, size_t sfo_size, NkIsoMetadata *meta) {
    if (!sfo || sfo_size < 20 || !meta ||
        memcmp(sfo, SFO_MAGIC, sizeof(SFO_MAGIC)) != 0) return false;

    uint32_t key_table_off = read_le32(sfo + 8);
    uint32_t data_table_off = read_le32(sfo + 12);
    uint32_t entry_count = read_le32(sfo + 16);
    uint32_t number = 0, total = 0;
    bool have_number = false, have_total = false;
    if (entry_count > 256 || key_table_off > data_table_off ||
        data_table_off > sfo_size || 20u + (size_t)entry_count * 16u > key_table_off) {
        return false;
    }

    for (uint32_t index = 0; index < entry_count; index++) {
        size_t entry_off = 20u + (size_t)index * 16u;
        uint16_t key_off = read_le16(sfo + entry_off);
        uint16_t data_fmt = read_le16(sfo + entry_off + 2);
        uint32_t data_len = read_le32(sfo + entry_off + 4);
        uint32_t max_len = read_le32(sfo + entry_off + 8);
        uint32_t data_off = read_le32(sfo + entry_off + 12);

        if (key_off > data_table_off - key_table_off) return false;
        size_t abs_key_off = (size_t)key_table_off + key_off;
        const char *key = (const char *)&sfo[abs_key_off];
        size_t key_limit = (size_t)data_table_off - abs_key_off;
        size_t key_len = 0;
        while (key_len < key_limit && key[key_len] != '\0') key_len++;
        if (key_len == key_limit) return false;

        /* A value that lies past the end of the file cannot be read. For DISC_ID,
         * TITLE and DISC_VERSION that refuses the SFO; another key is left unread,
         * since the disc's identity does not depend on it (parse_param_sfo in
         * tools/nk_core/iso_inspect.py notes it). */
        if (data_off > sfo_size - data_table_off ||
            data_len > sfo_size - data_table_off - data_off) {
            if (sfo_key_is_identity(key)) return false;
            continue;
        }
        size_t abs_data_off = (size_t)data_table_off + data_off;
        if (max_len < data_len) return false;
        const uint8_t *raw_value = &sfo[abs_data_off];

        if (sfo_key_is_identity(key) && data_fmt != SFO_FMT_UTF8 &&
            data_fmt != SFO_FMT_UTF8_SPECIAL) {
            snprintf(meta->error_message, sizeof(meta->error_message),
                "SFO key '%.32s' declares parameter format 0x%04x, which is not a UTF-8 string",
                key, (unsigned)data_fmt);
            return false;
        }

        size_t value_len = data_fmt == SFO_FMT_UTF8 ||
            data_fmt == SFO_FMT_UTF8_SPECIAL ? (size_t)data_len : 0;
        if (data_fmt == SFO_FMT_UTF8) {
            /* A NUL-terminated string ends at its first NUL; bytes after it are not
             * part of the value. */
            const uint8_t *terminator = (const uint8_t *)memchr(raw_value, 0, value_len);
            if (terminator) value_len = (size_t)(terminator - raw_value);
        }
        /* DISC_ID and DISC_VERSION name the disc exactly and are never repaired.
         * TITLE is shown to a person: ill-formed UTF-8 there is shown as U+FFFD. */
        bool exact_text = strcmp(key, "DISC_ID") == 0 || strcmp(key, "DISC_VERSION") == 0;
        if (exact_text && !sfo_utf8_valid(raw_value, value_len)) {
            snprintf(meta->error_message, sizeof(meta->error_message),
                "SFO key '%.32s' is not valid UTF-8", key);
            return false;
        }
        if (data_fmt == SFO_FMT_UINT32 && data_len < 4) return false;
        /* Optional display data. A duplicate or mistyped field cannot identify a pair. */
        if (!strcmp(key, "DISC_NUMBER") || !strcmp(key, "DISC_TOTAL")) {
            bool is_number = !strcmp(key, "DISC_NUMBER");
            bool *seen = is_number ? &have_number : &have_total;
            uint32_t *field = is_number ? &number : &total;
            *field = !*seen && data_fmt == SFO_FMT_UINT32 && data_len == 4 ? read_le32(raw_value) : 0;
            *seen = true;
        }
        bool is_title = strcmp(key, "TITLE") == 0;
        if (!exact_text && !is_title) continue;

        char value[NK_MAX_TITLE_LEN];
        if (is_title) {
            if (!sfo_utf8_display_copy(raw_value, value_len, value, sizeof(value))) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "SFO key '%.32s' is too long", key);
                return false;
            }
        } else {
            if (value_len >= sizeof(value)) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "SFO key '%.32s' is too long", key);
                return false;
            }
            if (value_len > 0) memcpy(value, raw_value, value_len);
            value[value_len] = '\0';
        }

        if (strcmp(key, "DISC_ID") == 0) {
            /* The disc's own ID: 1 to 31 printable ASCII characters that do not
               normalise to nothing (disc_id_library_key in iso_inspect.py). It is
               kept as it is; a nine-character ID is also named in disc_id, and
               nk_iso_inspect decides whether that is the library key. */
            char normalized[NK_MAX_DISC_ID_LEN];
            bool printable = value_len > 0 && value_len < sizeof(meta->sfo_disc_id);
            for (size_t i = 0; printable && i < value_len; i++) {
                printable = raw_value[i] >= 0x20u && raw_value[i] <= 0x7eu;
            }
            if (printable) {
                sfo_copy_disc_id(normalized, sizeof(normalized), value);
                printable = normalized[0] != '\0';
            }
            if (!printable) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "SFO key 'DISC_ID' is not 1 to 31 printable ASCII characters");
                return false;
            }
            if (meta->sfo_disc_id[0] != '\0') {
                char previous[NK_MAX_DISC_ID_LEN];
                sfo_copy_disc_id(previous, sizeof(previous), meta->sfo_disc_id);
                if (strcmp(previous, normalized) != 0) {
                    snprintf(meta->error_message, sizeof(meta->error_message),
                        "Conflicting duplicate SFO key 'DISC_ID' rejected as ambiguous");
                    return false;
                }
                continue;
            }
            memcpy(meta->sfo_disc_id, value, value_len + 1);
            if (sfo_disc_id_valid(normalized)) {
                memcpy(meta->disc_id, normalized, strlen(normalized) + 1);
            }
        } else if (strcmp(key, "TITLE") == 0) {
            if (meta->title_name[0] != '\0' && strcmp(meta->title_name, value) != 0) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "Conflicting duplicate SFO key 'TITLE' rejected as ambiguous");
                return false;
            }
            memcpy(meta->title_name, value, strlen(value) + 1);
        } else if (strcmp(key, "DISC_VERSION") == 0) {
            if (meta->disc_version[0] != '\0' && strcmp(meta->disc_version, value) != 0) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "Conflicting duplicate SFO key 'DISC_VERSION' rejected as ambiguous");
                return false;
            }
            if (strlen(value) >= sizeof(meta->disc_version)) {
                snprintf(meta->error_message, sizeof(meta->error_message),
                    "SFO key 'DISC_VERSION' is too long");
                return false;
            }
            memcpy(meta->disc_version, value, strlen(value) + 1);
        }
    }
    meta->disc_number = total == 2 && number <= 2 ? number : 0;
    return true;
}

#ifndef NK_ISO_NO_PLAYER_EXTRAS
#define PBP_HEADER_SIZE 40u
#define PBP_SECTION_COUNT 8u
static const uint8_t PBP_MAGIC[4] = { 0x00, 'P', 'B', 'P' };

/* Identify a PlayStation Store package and refuse it at a named boundary.
 * A PBP package is not a disc image regardless of its file name or extension,
 * so reading it as ISO9660 can only produce a misleading error. Only the
 * PARAM.SFO section header is parsed, through the shared parser, so the
 * message can name the title and disc ID the package carries. No package
 * section is extracted or executed.
 *
 * Always returns a failure code with meta->boundary_code and
 * meta->error_message set. */
static NkResult nk_iso_inspect_pbp(FILE *f, uint64_t file_size,
                                   const uint8_t *header, size_t header_len,
                                   NkIsoMetadata *meta) {
    if (header_len < PBP_HEADER_SIZE) {
        snprintf(meta->boundary_code, sizeof(meta->boundary_code), "PBP_HEADER_TRUNCATED");
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "This PlayStation Store package (PBP) is not complete. Use a complete copy "
                 "of the file.");
        return NK_ERROR_INVALID_ISO;
    }

    uint32_t offsets[PBP_SECTION_COUNT];
    for (uint32_t index = 0; index < PBP_SECTION_COUNT; index++) {
        offsets[index] = read_le32(header + 8u + index * 4u);
    }
    bool ascending = true;
    for (uint32_t index = 0; index + 1 < PBP_SECTION_COUNT; index++) {
        if (offsets[index] > offsets[index + 1]) ascending = false;
    }
    if (offsets[0] < PBP_HEADER_SIZE || !ascending ||
        (uint64_t)offsets[PBP_SECTION_COUNT - 1] > file_size) {
        snprintf(meta->boundary_code, sizeof(meta->boundary_code), "PBP_OFFSETS_INVALID");
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "This PlayStation Store package (PBP) has a section table that is not "
                 "ascending or that points past the end of the file.");
        return NK_ERROR_INVALID_ISO;
    }

    uint64_t sfo_start = offsets[0];
    uint64_t sfo_size = (uint64_t)offsets[1] - (uint64_t)offsets[0];
    if (sfo_size < 20u || sfo_size > (uint64_t)NK_ISO_MAX_SFO_BYTES ||
        sfo_size > file_size - sfo_start) {
        snprintf(meta->boundary_code, sizeof(meta->boundary_code), "PBP_SFO_INVALID");
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "The title information (PARAM.SFO) inside this PlayStation Store "
                 "package (PBP) is missing, oversized, or malformed.");
        return NK_ERROR_INVALID_ISO;
    }

    uint8_t *sfo = (uint8_t *)malloc((size_t)sfo_size);
    if (!sfo) {
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "Could not allocate %llu bytes to read the package title information",
                 (unsigned long long)sfo_size);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    bool parsed =
        nk_fseek64(f, (int64_t)sfo_start, SEEK_SET) == 0 &&
        fread(sfo, 1, (size_t)sfo_size, f) == (size_t)sfo_size &&
        nk_iso_parse_sfo_buffer(sfo, (size_t)sfo_size, meta) &&
        meta->disc_id[0] != '\0' && sfo_disc_id_valid(meta->disc_id);
    free(sfo);
    if (!parsed) {
        snprintf(meta->boundary_code, sizeof(meta->boundary_code), "PBP_SFO_INVALID");
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "The title information (PARAM.SFO) inside this PlayStation Store "
                 "package (PBP) is missing, oversized, or malformed.");
        return NK_ERROR_INVALID_ISO;
    }

    char title[NK_MAX_TITLE_LEN];
    snprintf(title, sizeof(title), "%s", meta->title_name);
    for (size_t index = 0; title[index] != '\0'; index++) {
        unsigned char c = (unsigned char)title[index];
        if (c < 0x20u || c == 0x7fu) title[index] = '?';
    }
    char tail[156];
    if (title[0] != '\0') {
        snprintf(tail, sizeof(tail), " Title: %s (ID: %.9s)", title, meta->disc_id);
    } else {
        snprintf(tail, sizeof(tail), " ID: %.9s", meta->disc_id);
    }
    snprintf(meta->error_message, sizeof(meta->error_message),
             "This is a PlayStation Store package (PBP), not a disc image. "
             "The player converts PSN UMD games.%s", tail);
    snprintf(meta->boundary_code, sizeof(meta->boundary_code), "PBP_PACKAGE_UNSUPPORTED");
    return NK_ERROR_INVALID_ISO;
}

static bool nk_iso_non_retail_identity(const char *iso_path, const uint8_t *sfo,
                                       uint32_t sfo_size, NkIsoMetadata *meta);

/* ECMA-119 9.1: a record is 33 fixed bytes and an identifier of at least one byte, all inside
 * rec_len. A record's fields are read only after this holds. */
static bool nk_iso_dir_record_fits(const uint8_t *record, uint8_t rec_len) {
    return rec_len >= 34u && record[32] != 0 && 33u + record[32] <= rec_len;
}

/* The directory scan of nk_iso_inspect (the rule in docs/ARCHITECTURE.md, "The PARAM.SFO lookup
 * rule"). dir_label names the directory in a refusal ("root" or "PSP_GAME"). Records are read in
 * order and every record before the match must be well formed, a non-matching one included:
 * ECMA-119 6.8.1.1 (no sector crossing), a length that holds its identifier, equal both-endian
 * copies of its extent (7.3.3). The first record that name matches, by the reader's rule
 * (nk_iso_name_matches), ends the scan: its extent must lie inside the image, else the scan is
 * refused with outside_message and a later record of the name is never consulted. Whether the
 * match is a directory is the caller's to judge (*out_is_dir). Every refusal text is written to
 * error_message. Unlike nk_iso_find_in_dir, which passes an outside record over for the reader's
 * lookups, a PARAM.SFO lookup never reads such a disc as one without the file. */
typedef enum { NK_ISO_SCAN_ABSENT, NK_ISO_SCAN_FOUND, NK_ISO_SCAN_REFUSED } NkIsoScan;

static NkIsoScan nk_iso_inspect_scan(const uint8_t *dir, size_t size, const char *dir_label,
                                     const char *name, uint64_t file_size,
                                     const char *outside_message, uint32_t *out_lba,
                                     uint32_t *out_size, bool *out_is_dir, char *error_message,
                                     size_t error_cap) {
    size_t off = 0;
    while (off < size) {
        uint8_t rec_len = dir[off];
        if (rec_len == 0) {
            off = ((off / SECTOR_SIZE) + 1) * SECTOR_SIZE;
            continue;
        }
        if ((off % SECTOR_SIZE) + rec_len > SECTOR_SIZE) {
            snprintf(error_message, error_cap,
                     "Malformed ISO: %s directory record length %u at offset %zu crosses "
                     "2048-byte sector boundary (ECMA-119 6.8.1.1)",
                     dir_label, (unsigned int)rec_len, off);
            return NK_ISO_SCAN_REFUSED;
        }
        if (off + rec_len > size) {
            snprintf(error_message, error_cap,
                     "Malformed ISO: %s directory record truncated before sector end", dir_label);
            return NK_ISO_SCAN_REFUSED;
        }
        if (!nk_iso_dir_record_fits(&dir[off], rec_len)) {
            snprintf(error_message, error_cap,
                     "Malformed ISO: %s directory record at offset %zu is too short for its "
                     "identifier", dir_label, off);
            return NK_ISO_SCAN_REFUSED;
        }
        uint32_t lba_le = read_le32(&dir[off + 2]);
        uint32_t lba_be = read_be32(&dir[off + 6]);
        uint32_t size_le = read_le32(&dir[off + 10]);
        uint32_t size_be = read_be32(&dir[off + 14]);
        if (lba_le != lba_be || size_le != size_be) {
            snprintf(error_message, error_cap,
                     "Malformed ISO: %s directory record at offset %zu has conflicting "
                     "both-endian extent copies (ECMA-119 7.3.3)", dir_label, off);
            return NK_ISO_SCAN_REFUSED;
        }
        if (nk_iso_name_matches(name, &dir[off + 33], dir[off + 32])) {
            uint64_t ext_off = (uint64_t)lba_le * SECTOR_SIZE;
            if (ext_off > file_size || (uint64_t)size_le > file_size - ext_off) {
                snprintf(error_message, error_cap, "%s", outside_message);
                return NK_ISO_SCAN_REFUSED;
            }
            *out_lba = lba_le;
            *out_size = size_le;
            *out_is_dir = (dir[off + 25] & 0x02u) != 0;
            return NK_ISO_SCAN_FOUND;
        }
        off += rec_len;
    }
    return NK_ISO_SCAN_ABSENT;
}

/* One directory extent, read whole, or a refusal by name: a directory that cannot be buffered or
 * read is never read as one without PSP_GAME or PARAM.SFO. The extent is inside the image (the
 * caller checked it). */
static NkResult nk_iso_inspect_read_dir(FILE *f, uint32_t lba, uint32_t size, const char *label,
                                        uint8_t **out_buf, NkIsoMetadata *meta) {
    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) {
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "Out of memory reading the %s directory (%u bytes)", label, (unsigned int)size);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    if (nk_fseek64(f, (int64_t)lba * SECTOR_SIZE, SEEK_SET) != 0 ||
        fread(buf, 1, size, f) != size) {
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "Could not read the %s directory (%u bytes)", label, (unsigned int)size);
        free(buf);
        return NK_ERROR_INVALID_ISO;
    }
    *out_buf = buf;
    return NK_OK;
}

NkResult nk_iso_inspect(const char *iso_path, NkIsoMetadata *out_meta) {
    if (!iso_path || !out_meta) return NK_ERROR_GENERIC;
    memset(out_meta, 0, sizeof(*out_meta));
    /* disc_version is deliberately left empty here. nk_iso_parse_sfo_buffer treats a
       non-empty value as evidence that a DISC_VERSION key was already seen, so
       pre-seeding a default made the first genuine entry look like a
       conflicting duplicate and rejected every disc whose version was not
       "1.00". The default is applied after parsing, only if the key was
       actually absent. */

    /* A path that names a Windows device is refused by name before it is looked up or
       opened (#3337); nk_iso_reader_open refuses it as well. */
    if (nk_shared_path_is_device(iso_path)) {
        static const char code[] = "DISC_PATH_IS_DEVICE";
        _Static_assert(sizeof(code) <= sizeof(out_meta->boundary_code),
                       "the device-path code fits the boundary code field");
        memcpy(out_meta->boundary_code, code, sizeof(code));
        int written = snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                               "This path names a Windows device, not a disc image file. Choose "
                               "a disc image file instead. Path: %s",
                               iso_path);
        if (written < 0 || (size_t)written >= sizeof(out_meta->error_message)) {
            static const char shorter[] =
                "This path names a Windows device, not a disc image file. Choose a disc image "
                "file instead.";
            _Static_assert(sizeof(shorter) <= sizeof(out_meta->error_message),
                           "the short device-path message fits the message field");
            memcpy(out_meta->error_message, shorter, sizeof(shorter));
        }
        return NK_ERROR_INVALID_ISO;
    }

    if (!nk_platform_file_exists(iso_path)) {
        snprintf(out_meta->error_message, sizeof(out_meta->error_message), "ISO file does not exist: %s", iso_path);
        return NK_ERROR_FILE_NOT_FOUND;
    }

    FILE *f = nk_fopen_utf8(iso_path, "rb");
    if (!f) {
        snprintf(out_meta->error_message, sizeof(out_meta->error_message), "Could not open ISO file: %s", iso_path);
        return NK_ERROR_IO;
    }

    nk_fseek64(f, 0, SEEK_END);
    out_meta->file_size_bytes = nk_ftell64(f);
    nk_fseek64(f, 0, SEEK_SET);

    uint64_t file_size = (uint64_t)out_meta->file_size_bytes;

    uint8_t pbp_header[PBP_HEADER_SIZE];
    size_t pbp_header_len = 0;
    if (file_size >= sizeof(PBP_MAGIC)) {
        pbp_header_len = fread(pbp_header, 1, sizeof(pbp_header), f);
    }
    if (pbp_header_len >= sizeof(PBP_MAGIC) &&
        memcmp(pbp_header, PBP_MAGIC, sizeof(PBP_MAGIC)) == 0) {
        NkResult pbp_result = nk_iso_inspect_pbp(f, file_size, pbp_header,
                                                 pbp_header_len, out_meta);
        fclose(f);
        return pbp_result;
    }
    /* A compressed disc image (CISO, written as .cso; its LZ4 form ZISO, .zso;
       or a CHD) starts with its own magic instead of the ISO9660 layout. It is
       expanded once into a plain .iso when it is added (nk_disc_expand.c), and
       only that .iso is inspected; name the compressed file here instead of
       reading it as a broken ISO. */
    if ((pbp_header_len >= 4u &&
         (memcmp(pbp_header, "CISO", 4) == 0 || memcmp(pbp_header, "ZISO", 4) == 0)) ||
        (pbp_header_len >= 8u && memcmp(pbp_header, "MComprHD", 8) == 0)) {
        const char *extension = pbp_header[0] == 'C' ? ".cso"
                              : pbp_header[0] == 'Z' ? ".zso" : ".chd";
        snprintf(out_meta->boundary_code, sizeof(out_meta->boundary_code),
                 "DISC_IMAGE_NOT_EXPANDED");
        snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                 "This is a compressed disc image (%s). Nakagawa expands it into a plain "
                 ".iso when you add it to the library; add it there.", extension);
        fclose(f);
        return NK_ERROR_INVALID_ISO;
    }

    if (file_size < (uint64_t)(PVD_SECTOR + 1) * SECTOR_SIZE) {
        fclose(f);
        snprintf(out_meta->error_message, sizeof(out_meta->error_message), "File is too small to be a valid ISO9660 image");
        return NK_ERROR_INVALID_ISO;
    }

    /* Read PVD at sector 16 */
    uint8_t pvd[SECTOR_SIZE];
    nk_fseek64(f, (int64_t)PVD_SECTOR * SECTOR_SIZE, SEEK_SET);
    if (fread(pvd, 1, SECTOR_SIZE, f) != SECTOR_SIZE) {
        fclose(f);
        snprintf(out_meta->error_message, sizeof(out_meta->error_message), "Failed reading Primary Volume Descriptor");
        return NK_ERROR_INVALID_ISO;
    }

    if (pvd[0] != 0x01 || memcmp(&pvd[1], "CD001", 5) != 0) {
        fclose(f);
        snprintf(out_meta->error_message, sizeof(out_meta->error_message), "Not a valid ISO9660 image (missing CD001)");
        return NK_ERROR_INVALID_ISO;
    }

    /* Extract Volume ID (bytes 40..71) */
    char vol_id[33];
    memset(vol_id, 0, sizeof(vol_id));
    memcpy(vol_id, &pvd[40], 32);

    /* Trim trailing spaces */
    for (int i = 31; i >= 0; i--) {
        if (vol_id[i] == ' ' || vol_id[i] == '\0') {
            vol_id[i] = '\0';
        } else {
            break;
        }
    }
    snprintf(out_meta->volume_id, sizeof(out_meta->volume_id), "%s", vol_id);

    /* PSP_GAME/PARAM.SFO is found by the one rule written in docs/ARCHITECTURE.md
       ("The PARAM.SFO lookup rule"), which tools/nk_core/iso_inspect.py
       (_lookup_param_sfo) follows too and tools/test_iso_parity.py holds the two to: the root
       directory and then PSP_GAME are scanned by nk_iso_inspect_scan, each name matched by the
       reader's rule (nk_iso_name_matches). The root extent is the one nk_iso_reader_open applies,
       so a disc this accepts is one the reader, the classifier and the stager can open too. */
    uint32_t root_lba = 0;
    uint32_t root_size = 0;
    if (!nk_iso_pvd_root_extent(pvd, file_size, &root_lba, &root_size) ||
        (pvd[156 + 25] & 0x02u) == 0) {
        fclose(f);
        snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                 "Root directory extent is invalid (its both-endian copies differ, it is "
                 "empty or too large, it is not marked as a directory, or it extends beyond "
                 "the ISO file)");
        return NK_ERROR_INVALID_ISO;
    }

    uint32_t psp_game_lba = 0;
    uint32_t psp_game_size = 0;
    bool psp_game_is_dir = false;
    uint8_t *dir_buf = NULL;
    NkResult read_result = nk_iso_inspect_read_dir(f, root_lba, root_size, "root", &dir_buf, out_meta);
    if (read_result != NK_OK) {
        fclose(f);
        return read_result;
    }
    NkIsoScan scan = nk_iso_inspect_scan(dir_buf, root_size, "root", "PSP_GAME", file_size,
                                         "PSP_GAME directory extent is invalid", &psp_game_lba,
                                         &psp_game_size, &psp_game_is_dir, out_meta->error_message,
                                         sizeof(out_meta->error_message));
    free(dir_buf);
    dir_buf = NULL;
    if (scan == NK_ISO_SCAN_REFUSED) {
        fclose(f);
        return NK_ERROR_INVALID_ISO;
    }
    if (scan == NK_ISO_SCAN_FOUND) {
        const char *bad = NULL;
        if (!psp_game_is_dir) {
            bad = "PSP_GAME is not a directory";
        } else if (psp_game_size == 0) {
            bad = "PSP_GAME directory is empty";
        } else if (psp_game_size > NK_ISO_MAX_DIR_BYTES) {
            /* The reader refuses to buffer this directory, so no later step could
               open PSP_GAME either: refuse it here, not through a smaller window. */
            snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                     "PSP_GAME directory extent is larger than %u bytes",
                     (unsigned int)NK_ISO_MAX_DIR_BYTES);
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        if (bad) {
            snprintf(out_meta->error_message, sizeof(out_meta->error_message), "%s", bad);
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        out_meta->has_psp_game_folder = true;
    }

    uint32_t sfo_lba = 0;
    uint32_t sfo_size = 0;

    /* True only when disc_id came from a parsed, validated PARAM.SFO structure.
       A disc id recovered by scanning raw image bytes is a guess: the byte
       sequence "TEST00001" occurring anywhere in 64 MiB of image data is not
       evidence that this disc is that title. Such an id may be reported, but it
       must never satisfy the catalog and mark the disc supported/verified. */
    bool identity_structured = false;

    if (out_meta->has_psp_game_folder) {
        read_result = nk_iso_inspect_read_dir(f, psp_game_lba, psp_game_size, "PSP_GAME", &dir_buf,
                                              out_meta);
        if (read_result != NK_OK) {
            fclose(f);
            return read_result;
        }
        bool sfo_is_dir = false;
        scan = nk_iso_inspect_scan(dir_buf, psp_game_size, "PSP_GAME", "PARAM.SFO", file_size,
                                   "PSP_GAME/PARAM.SFO extent is invalid", &sfo_lba, &sfo_size,
                                   &sfo_is_dir, out_meta->error_message,
                                   sizeof(out_meta->error_message));
        free(dir_buf);
        dir_buf = NULL;
        if (scan == NK_ISO_SCAN_REFUSED) {
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        const char *bad = NULL;
        if (scan == NK_ISO_SCAN_FOUND) {
            if (sfo_is_dir) {
                bad = "PSP_GAME/PARAM.SFO is a directory";
            } else if (sfo_size == 0) {
                bad = "PSP_GAME/PARAM.SFO is empty";
            } else if (sfo_size < 20u || sfo_size > NK_ISO_MAX_SFO_BYTES) {
                bad = "PSP_GAME/PARAM.SFO has an unsupported size";
            }
        }
        if (bad) {
            snprintf(out_meta->error_message, sizeof(out_meta->error_message), "%s", bad);
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
    }

    if (sfo_size > 0) {
        uint64_t sfo_offset = (uint64_t)sfo_lba * SECTOR_SIZE;
        if (sfo_size > NK_ISO_MAX_SFO_BYTES || sfo_offset > file_size ||
            (uint64_t)sfo_size > file_size - sfo_offset) {
            snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                "PSP_GAME/PARAM.SFO extent is invalid");
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        uint8_t *sfo_buf = (uint8_t *)malloc(sfo_size);
        if (!sfo_buf) {
            fclose(f);
            return NK_ERROR_OUT_OF_MEMORY;
        }
        nk_fseek64(f, (int64_t)sfo_offset, SEEK_SET);
        if (fread(sfo_buf, 1, sfo_size, f) != sfo_size ||
            !nk_iso_parse_sfo_buffer(sfo_buf, sfo_size, out_meta) ||
            out_meta->sfo_disc_id[0] == '\0') {
            if (out_meta->error_message[0] == '\0') {
                snprintf(out_meta->error_message, sizeof(out_meta->error_message),
                    "PSP_GAME/PARAM.SFO is malformed");
            }
            free(sfo_buf);
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        /* A retail or synthetic ID is its own key; any other disc is keyed by
           its contents, or refused when it has no main executable to read. */
        if (!nk_disc_id_keyed_as_is(out_meta->disc_id) &&
            !nk_iso_non_retail_identity(iso_path, sfo_buf, sfo_size, out_meta)) {
            free(sfo_buf);
            fclose(f);
            return NK_ERROR_INVALID_ISO;
        }
        free(sfo_buf);
        out_meta->param_sfo_parsed = true;
        identity_structured = true;
    }

    fclose(f);

    if (out_meta->disc_id[0] == '\0') {
        snprintf(out_meta->disc_id, sizeof(out_meta->disc_id), "UNKNOWN");
        snprintf(out_meta->title_name, sizeof(out_meta->title_name), "Unknown PSP Title");
    }

    /* The SFO carries no DISC_VERSION: record the conventional default now
       that parsing can no longer mistake it for a duplicate key. */
    if (out_meta->disc_version[0] == '\0') {
        snprintf(out_meta->disc_version, sizeof(out_meta->disc_version), "1.00");
    }

    /* Look up in native title catalog */
    char display_name[sizeof(out_meta->title_name)] = "";
    out_meta->is_supported = identity_structured &&
        nk_iso_catalog_match(out_meta->disc_id, out_meta->matched_title_id,
                             sizeof(out_meta->matched_title_id), display_name,
                             sizeof(display_name));
    if (!identity_structured) out_meta->matched_title_id[0] = '\0';
    out_meta->status = out_meta->is_supported ? NK_STATUS_VERIFIED : NK_STATUS_IDENTIFIED;
    if (out_meta->title_name[0] == '\0') {
        if (out_meta->is_supported) {
            snprintf(out_meta->title_name, sizeof(out_meta->title_name), "%s", display_name);
        } else {
            snprintf(out_meta->title_name, sizeof(out_meta->title_name), "PSP Title (%s)", out_meta->disc_id);
        }
    }

    /* Executable classification is advisory preflight data. A valid disc can
       still be inspected when its SYSDIR files are missing or unsupported. */
    (void)nk_iso_classify_executables(iso_path, &out_meta->executables);

    return NK_OK;
}

/* On overflow *out_sum is left unchanged. */
static bool nk_iso_checked_add_u64(uint64_t left, uint64_t right,
                                   uint64_t *out_sum) {
    uint64_t sum;
    if (!out_sum || !psnip_safe_uint64_add(&sum, left, right)) return false;
    *out_sum = sum;
    return true;
}

static bool nk_iso_extent_span_valid(NkIsoReader *reader, uint32_t lba,
                                     uint32_t size, uint64_t offset,
                                     uint32_t bytes) {
    if (!reader) return false;
    uint64_t file_offset = (uint64_t)lba * SECTOR_SIZE;
    uint64_t file_size = nk_iso_reader_file_size(reader);
    return file_offset <= file_size && (uint64_t)size <= file_size - file_offset &&
           offset <= (uint64_t)size && (uint64_t)bytes <= (uint64_t)size - offset;
}

static bool nk_iso_read_extent_exact(NkIsoReader *reader, uint32_t lba,
                                     uint32_t size, uint64_t offset,
                                     void *dst, uint32_t bytes) {
    if (!dst || !nk_iso_extent_span_valid(reader, lba, size, offset, bytes)) {
        return false;
    }
    return nk_iso_reader_read(reader, lba, offset, dst, bytes) == (int)bytes;
}

static void nk_iso_sha256_update_u64(NkSha256 *ctx, uint64_t value) {
    uint8_t bytes[8];
    for (size_t i = 0; i < 8u; i++) bytes[i] = (uint8_t)(value >> (8u * i));
    nk_sha256_update(ctx, bytes, sizeof(bytes));
}

static void nk_iso_classify_executable(NkIsoReader *reader, const char *path,
                                       NkIsoExecutableCandidate *out);

/* Hashes one file's length, as a little-endian 64-bit integer, then its bytes. */
static bool nk_iso_sha256_update_extent(NkSha256 *ctx, NkIsoReader *reader, uint32_t lba,
                                        uint32_t size, uint8_t *buffer, uint32_t chunk) {
    nk_iso_sha256_update_u64(ctx, size);
    for (uint32_t offset = 0; offset < size;) {
        uint32_t count = size - offset < chunk ? size - offset : chunk;
        if (!nk_iso_read_extent_exact(reader, lba, size, offset, buffer, count)) return false;
        nk_sha256_update(ctx, buffer, count);
        offset += count;
    }
    return true;
}

/* Keys a non-retail disc by its contents (_non_retail_identity in
 * tools/nk_core/iso_inspect.py): SHA-256 over a domain tag, then PARAM.SFO and
 * PSP_GAME/SYSDIR/EBOOT.BIN, each preceded by its length as a little-endian
 * 64-bit integer. A disc whose EBOOT.BIN is empty or zero-filled and which has
 * a BOOT.BIN file of 1 byte to NK_ISO_MAX_EXECUTABLE_BYTES, whatever it holds,
 * is keyed over BOOT.BIN too, under the v2 tag; every other disc keeps its v1
 * key. Nothing on the disc is changed. Without a readable EBOOT.BIN (or such a
 * BOOT.BIN) the disc cannot be told apart from other discs and is refused; a
 * BOOT.BIN that cannot be read is refused naming BOOT.BIN. */
static bool nk_iso_non_retail_identity(const char *iso_path, const uint8_t *sfo,
                                       uint32_t sfo_size, NkIsoMetadata *meta) {
    static const char domain_v1[] = "nakagawa-non-retail-disc-key-v1";
    static const char domain_v2[] = "nakagawa-non-retail-disc-key-v2";
    enum { CHUNK = 64 * 1024 };
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    uint8_t *buffer = (uint8_t *)malloc(CHUNK);
    uint32_t lba = 0, size = 0, boot_lba = 0, boot_size = 0;
    bool is_directory = false;
    bool boot_keyed = false;
    /* Set once BOOT.BIN is what failed, so the refusal names it. */
    bool boot_unreadable = false;
    bool ok = reader && buffer &&
        nk_iso_reader_lookup(reader, "PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &size,
                             &is_directory) == 0 &&
        !is_directory && size <= NK_ISO_MAX_EXECUTABLE_BYTES &&
        nk_iso_extent_span_valid(reader, lba, size, 0, size);
    if (ok) {
        /* The v2 key is chosen by the disc's structure alone: an empty or
           zero-filled EBOOT.BIN and a BOOT.BIN file of 1 byte to
           NK_ISO_MAX_EXECUTABLE_BYTES, whatever it holds, so no rule about what
           an executable may contain moves a disc between keys. A BOOT.BIN that
           cannot be resolved is refused by name, and so is one whose only
           records lie outside the image (a truncated dump), which must not
           quietly get the v1 key (_non_retail_identity reads both the same way). */
        NkIsoExecutableCandidate eboot;
        nk_iso_classify_executable(reader, "PSP_GAME/SYSDIR/EBOOT.BIN", &eboot);
        if (eboot.kind == NK_ISO_EXEC_EMPTY_OR_ZERO) {
            bool boot_is_directory = false;
            bool boot_outside = false;
            NkResult found = nk_iso_reader_resolve_detail(
                reader, "PSP_GAME/SYSDIR/BOOT.BIN", &boot_lba, &boot_size, &boot_is_directory,
                &boot_outside);
            if (found == NK_OK) {
                boot_keyed = !boot_is_directory && boot_size > 0 &&
                             boot_size <= NK_ISO_MAX_EXECUTABLE_BYTES;
            } else if (found != NK_ERROR_FILE_NOT_FOUND || boot_outside) {
                boot_unreadable = true;
            }
        }
        ok = !boot_unreadable && (size > 0 || boot_keyed);
    }
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    if (boot_keyed) {
        nk_sha256_update(&ctx, (const uint8_t *)domain_v2, sizeof(domain_v2));
    } else {
        nk_sha256_update(&ctx, (const uint8_t *)domain_v1, sizeof(domain_v1));
    }
    nk_iso_sha256_update_u64(&ctx, sfo_size);
    nk_sha256_update(&ctx, sfo, sfo_size);
    ok = ok && nk_iso_sha256_update_extent(&ctx, reader, lba, size, buffer, (uint32_t)CHUNK);
    if (ok && boot_keyed) {
        ok = nk_iso_sha256_update_extent(&ctx, reader, boot_lba, boot_size, buffer,
                                         (uint32_t)CHUNK);
    }
    /* Any read failing while a BOOT.BIN-keyed disc is hashed is refused as
       _non_retail_identity refuses it, naming BOOT.BIN. */
    if (boot_keyed && !ok) boot_unreadable = true;
    /* A v2-keyed disc also carries its v1 key: a library entry made before v2
       holds that one and keeps it (nk_iso_library_key_match). */
    uint8_t legacy_digest[32] = {0};
    if (ok && boot_keyed) {
        NkSha256 legacy;
        nk_sha256_init(&legacy);
        nk_sha256_update(&legacy, (const uint8_t *)domain_v1, sizeof(domain_v1));
        nk_iso_sha256_update_u64(&legacy, sfo_size);
        nk_sha256_update(&legacy, sfo, sfo_size);
        ok = nk_iso_sha256_update_extent(&legacy, reader, lba, size, buffer, (uint32_t)CHUNK);
        boot_unreadable = !ok;
        if (ok) nk_sha256_finish(&legacy, legacy_digest);
    }
    free(buffer);
    if (reader) nk_iso_reader_close(reader);
    if (!ok && boot_unreadable) {
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "PARAM.SFO names this disc '%s', which is not a retail disc ID, and its "
                 "PSP_GAME/SYSDIR/EBOOT.BIN is empty or all zeros but PSP_GAME/SYSDIR/BOOT.BIN is "
                 "unreadable, so the disc cannot be identified by its contents", meta->sfo_disc_id);
        return false;
    }
    if (!ok) {
        snprintf(meta->error_message, sizeof(meta->error_message),
                 "PARAM.SFO names this disc '%s', which is not a retail disc ID, and "
                 "PSP_GAME/SYSDIR/EBOOT.BIN is missing or unreadable, so the disc "
                 "cannot be identified by its contents", meta->sfo_disc_id);
        return false;
    }
    uint8_t digest[32];
    static const char hex[] = "0123456789abcdef";
    nk_sha256_finish(&ctx, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        meta->identity_sha256[i * 2u] = hex[digest[i] >> 4];
        meta->identity_sha256[i * 2u + 1u] = hex[digest[i] & 15u];
    }
    meta->identity_sha256[64] = '\0';
    nk_non_retail_disc_key(digest, meta->disc_id);
    meta->non_retail = true;
    meta->disc_key_version = boot_keyed ? 2u : 1u;
    meta->legacy_disc_id[0] = '\0';
    meta->legacy_identity_sha256[0] = '\0';
    if (boot_keyed) {
        for (size_t i = 0; i < sizeof(legacy_digest); i++) {
            meta->legacy_identity_sha256[i * 2u] = hex[legacy_digest[i] >> 4];
            meta->legacy_identity_sha256[i * 2u + 1u] = hex[legacy_digest[i] & 15u];
        }
        meta->legacy_identity_sha256[64] = '\0';
        nk_non_retail_disc_key(legacy_digest, meta->legacy_disc_id);
    }
    return true;
}

NkIsoKeyMatch nk_iso_library_key_match(const char *image_key, uint32_t image_key_version,
                                       const char *legacy_key, const char *entry_key,
                                       uint32_t entry_key_version) {
    if (!image_key || !entry_key || !entry_key[0]) return NK_ISO_KEY_NO_MATCH;
    if (entry_key_version == 2u) {
        return image_key_version == 2u && strcmp(image_key, entry_key) == 0
                   ? NK_ISO_KEY_MATCH : NK_ISO_KEY_NO_MATCH;
    }
    if (image_key_version == 2u) {
        return legacy_key && legacy_key[0] && strcmp(legacy_key, entry_key) == 0
                   ? NK_ISO_KEY_MATCH_LEGACY : NK_ISO_KEY_NO_MATCH;
    }
    return strcmp(image_key, entry_key) == 0 ? NK_ISO_KEY_MATCH : NK_ISO_KEY_NO_MATCH;
}

bool nk_iso_catalog_match(const char *disc_id, char *out_title_id, size_t out_title_id_size,
                          char *out_display_name, size_t out_display_name_size) {
    if (out_title_id && out_title_id_size) out_title_id[0] = '\0';
    if (out_display_name && out_display_name_size) out_display_name[0] = '\0';
    if (!disc_id || !disc_id[0]) return false;
    nk_title_catalog_lock();
    const NkTitleEntry *entry = nk_title_catalog_find_by_disc_id_locked(disc_id);
    if (entry) {
        if (out_title_id && out_title_id_size) {
            snprintf(out_title_id, out_title_id_size, "%s", entry->id ? entry->id : "");
        }
        if (out_display_name && out_display_name_size) {
            snprintf(out_display_name, out_display_name_size, "%s",
                     entry->display_name ? entry->display_name : "");
        }
    }
    nk_title_catalog_unlock();
    return entry != NULL;
}

void nk_iso_title_for_key(char *title, size_t title_size, const char *image_key,
                          const char *key, const char *catalog_name) {
    char made[sizeof(((NkIsoMetadata *)0)->title_name)];
    if (!title || title_size == 0u || !image_key || !key) return;
    snprintf(made, sizeof(made), "PSP Title (%s)", image_key);
    if (strcmp(title, made) != 0) return;
    if (catalog_name && catalog_name[0]) {
        snprintf(title, title_size, "%s", catalog_name);
    } else {
        snprintf(title, title_size, "PSP Title (%s)", key);
    }
}

uint32_t nk_iso_library_key_for_image(const NkGameEntry *entries, int count,
                                      const char *image_key, uint32_t image_key_version,
                                      const char *legacy_key, char *out_key,
                                      size_t out_key_size) {
    if (!image_key || !out_key || out_key_size == 0u) return 0u;
    /* An entry holding this image's own key first; then an entry made before
       v2, which keeps the old key (metadata_for_new_library_record). */
    if (entries && image_key_version == 2u && legacy_key && legacy_key[0]) {
        for (int i = 0; i < count; i++) {
            if (nk_iso_library_key_match(image_key, image_key_version, legacy_key,
                                         entries[i].disc_id, entries[i].disc_key_version) ==
                NK_ISO_KEY_MATCH) {
                snprintf(out_key, out_key_size, "%s", image_key);
                return image_key_version;
            }
        }
        for (int i = 0; i < count; i++) {
            if (nk_iso_library_key_match(image_key, image_key_version, legacy_key,
                                         entries[i].disc_id, entries[i].disc_key_version) ==
                NK_ISO_KEY_MATCH_LEGACY) {
                snprintf(out_key, out_key_size, "%s", legacy_key);
                return 1u;
            }
        }
    }
    snprintf(out_key, out_key_size, "%s", image_key);
    return image_key_version;
}

/* The PSP ELF32/MIPS image layout rule, shared by every reader in this tree.
 * Python mirrors it in tools/nk_core/iso_inspect.py (_elf32_mips_layout_violation);
 * tests/parity keep the two in step. Returns NULL when the image is usable, or
 * the name of the first rule it breaks. Segment bytes are copied from the file
 * offset, so p_offset and p_vaddr need not be congruent modulo p_align. */
typedef struct {
    uint64_t start;
    uint64_t end;
} NkElfLoadSpan;

static const char *nk_elf32_mips_program_table_violation(
    NkElfImageRead read, void *context, uint64_t image_size, uint32_t phoff,
    uint16_t phnum, uint32_t entry, uint16_t type, bool module,
    uint8_t *program_headers, NkElfLoadSpan *spans);

static int nk_elf_load_span_compare(const void *left, const void *right) {
    const NkElfLoadSpan *a = (const NkElfLoadSpan *)left;
    const NkElfLoadSpan *b = (const NkElfLoadSpan *)right;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    if (a->end != b->end) return a->end < b->end ? -1 : 1;
    return 0;
}

const char *nk_elf32_mips_layout_violation(NkElfImageRead read, void *context,
                                           uint64_t image_size, bool module) {
    uint8_t header[52];
    if (!read) return "image-read-failed";
    if (image_size < sizeof(header)) return "header-truncated";
    if (!read(context, 0, header, sizeof(header))) return "image-read-failed";
    if (memcmp(header, "\x7f" "ELF", 4) != 0 || header[4] != 1 ||
        header[5] != 1 || header[6] != 1) return "header-magic";

    uint16_t type = read_le16(header + 16);
    uint16_t machine = read_le16(header + 18);
    uint32_t version = read_le32(header + 20);
    uint32_t entry = 0;  /* the start entry, resolved below (sr_prx_start_entry) */
    uint32_t phoff = read_le32(header + 28);
    uint32_t shoff = read_le32(header + 32);
    uint16_t ehsize = read_le16(header + 40);
    uint16_t phentsize = read_le16(header + 42);
    uint16_t phnum = read_le16(header + 44);
    uint16_t shentsize = read_le16(header + 46);
    uint16_t shnum = read_le16(header + 48);

    /* The analyzer takes relocatable (1), executable (2), shared (3) and the
       PSP PRX format (0xFFA0); many retail BOOT.BIN images are PRX-format. */
    if ((type != 1 && type != 2 && type != 3 && type != 0xFFA0u) ||
        machine != 8 || version != 1 || ehsize != sizeof(header)) {
        return "header-fields";
    }
    /* e_phnum is 16 bits and the table must lie inside the image (checked
       next): no smaller cap, since a separate executable on a disc can carry
       well over a hundred entries. */
    if (phentsize != 32 || phnum == 0 || phoff < ehsize) {
        return "program-table-fields";
    }
    uint64_t phend = 0;
    if (!nk_iso_checked_add_u64(phoff, (uint64_t)phentsize * phnum, &phend) ||
        phend > image_size) {
        return "program-table-bounds";
    }
    if (shnum != 0) {
        uint64_t shend = 0;
        if (shentsize != 40 || shoff < ehsize ||
            !nk_iso_checked_add_u64(shoff, (uint64_t)shentsize * shnum, &shend) ||
            shend > image_size) {
            return "section-table-bounds";
        }
    } else if (shoff != 0) {
        return "section-table-bounds";
    }

    /* Both buffers are sized by phnum (at most 65535 entries, inside the image). */
    uint8_t *program_headers = (uint8_t *)malloc((size_t)phnum * 32u);
    NkElfLoadSpan *spans = (NkElfLoadSpan *)malloc((size_t)phnum * sizeof(*spans));
    const char *violation = nk_elf32_mips_program_table_violation(
        read, context, image_size, phoff, phnum, entry, type, module,
        program_headers, spans);
    free(spans);
    free(program_headers);
    return violation;
}

static const char *nk_elf32_mips_program_table_violation(
    NkElfImageRead read, void *context, uint64_t image_size, uint32_t phoff,
    uint16_t phnum, uint32_t entry, uint16_t type, bool module,
    uint8_t *program_headers, NkElfLoadSpan *spans) {
    if (!program_headers || !spans) return "image-read-failed";
    if (!read(context, phoff, program_headers, (uint32_t)phnum * 32u)) {
        return "image-read-failed";
    }

    bool have_load = false;
    bool code_segment = false;
    uint32_t span_count = 0;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = program_headers + (size_t)i * 32u;
        uint32_t p_type = read_le32(ph + 0);
        uint32_t p_offset = read_le32(ph + 4);
        uint32_t p_vaddr = read_le32(ph + 8);
        uint32_t p_filesz = read_le32(ph + 16);
        uint32_t p_memsz = read_le32(ph + 20);
        uint32_t p_flags = read_le32(ph + 24);
        uint32_t p_align = read_le32(ph + 28);

        if ((uint64_t)p_offset + p_filesz > image_size) return "segment-file-range";
        if (p_type != 1) continue;
        if (p_memsz < p_filesz) return "segment-memory-below-file";
        uint64_t memory_end = (uint64_t)p_vaddr + p_memsz;
        if (memory_end > (uint64_t)UINT32_MAX + 1u) return "segment-memory-range";
        if (p_align > 1 && (p_align & (p_align - 1u)) != 0) {
            return "segment-alignment";
        }
        spans[span_count].start = p_vaddr;
        spans[span_count].end = memory_end;
        span_count++;
        have_load = true;
        bool executable = (p_flags & 1u) != 0;
        if (executable && p_filesz > 0) code_segment = true;
    }
    if (!have_load) return "no-load-segment";

    /* Loadable segments must not overlap: sorted by (start, end), any overlap
       shows between neighbours. */
    qsort(spans, span_count, sizeof(*spans), nk_elf_load_span_compare);
    for (uint32_t i = 0; i + 1 < span_count; i++) {
        if (spans[i].end > spans[i + 1].start) return "segment-overlap";
    }

    if (module && type == 0xFFA0u) return code_segment ? NULL : "no-code-segment";
    /* The PSP starts an executable at its module_start export, not at e_entry
       (sr_prx_start_entry in src/rt/prx_loader.h); that is the address that must be executable. */
    const char *start_violation = sr_prx_start_entry(read, context, image_size, &entry);
    if (start_violation) return start_violation;
    bool entry_executable = false;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = program_headers + (size_t)i * 32u;
        uint32_t p_vaddr = read_le32(ph + 8);
        if (read_le32(ph + 0) == 1u && (read_le32(ph + 24) & 1u) != 0 && entry >= p_vaddr &&
            (uint64_t)entry < (uint64_t)p_vaddr + read_le32(ph + 20)) {
            entry_executable = true;
        }
    }
    return entry_executable ? NULL : "entry-not-executable";
}

typedef struct {
    NkIsoReader *reader;
    uint32_t lba;
    uint32_t size;
} NkIsoElfImage;

static bool nk_iso_elf_image_read(void *context, uint64_t offset, void *dst,
                                  uint32_t bytes) {
    const NkIsoElfImage *image = (const NkIsoElfImage *)context;
    return nk_iso_read_extent_exact(image->reader, image->lba, image->size,
                                    offset, dst, bytes);
}

const char *nk_iso_elf32_mips_layout_violation(NkIsoReader *reader, uint32_t lba,
                                               uint32_t size, bool module) {
    NkIsoElfImage image = { reader, lba, size };
    return nk_elf32_mips_layout_violation(nk_iso_elf_image_read, &image, size, module);
}

bool nk_iso_elf32_mips_layout_usable(NkIsoReader *reader, uint32_t lba,
                                     uint32_t size, bool module) {
    return nk_iso_elf32_mips_layout_violation(reader, lba, size, module) == NULL;
}

static bool nk_iso_extent_is_zero_filled(NkIsoReader *reader, uint32_t lba,
                                         uint32_t size) {
    uint8_t buffer[8192];
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t remaining = (uint64_t)size - offset;
        uint32_t count = (uint32_t)(remaining < sizeof(buffer)
            ? remaining : sizeof(buffer));
        if (!nk_iso_read_extent_exact(reader, lba, size, offset, buffer, count)) {
            return false;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (buffer[i] != 0) return false;
        }
        offset += count;
    }
    return true;
}

static void nk_iso_classify_executable(NkIsoReader *reader, const char *path,
                                       NkIsoExecutableCandidate *out) {
    uint32_t lba = 0, size = 0;
    bool is_directory = false;
    uint8_t header[0x80] = { 0 };
    uint32_t header_size;

    memset(out, 0, sizeof(*out));
    out->kind = NK_ISO_EXEC_UNKNOWN;
    if (nk_iso_reader_lookup(reader, path, &lba, &size, &is_directory) != 0 ||
        is_directory || !nk_iso_extent_span_valid(reader, lba, size, 0, size)) {
        return;
    }
    out->present = true;
    out->size_bytes = size;
    if (size == 0) {
        out->kind = NK_ISO_EXEC_EMPTY_OR_ZERO;
        return;
    }
    if (size > NK_ISO_MAX_EXECUTABLE_BYTES) return;

    header_size = size < sizeof(header) ? size : (uint32_t)sizeof(header);
    if (!nk_iso_read_extent_exact(reader, lba, size, 0, header, header_size)) return;
    if (header_size >= 4 && memcmp(header, "\x7f" "ELF", 4) == 0) {
        if (nk_iso_elf32_mips_layout_usable(reader, lba, size, false)) {
            out->kind = NK_ISO_EXEC_MIPS_ELF32;
        }
        return;
    }
    if (header_size >= 4 && memcmp(header, "~SCE", 4) == 0) {
        out->kind = NK_ISO_EXEC_SCE_WRAPPER;
        return;
    }
    if (header_size >= 4 && memcmp(header, "\0PBP", 4) == 0) {
        out->kind = NK_ISO_EXEC_PBP;
        return;
    }
    if (header_size >= 4 && memcmp(header, "~PSP", 4) == 0) {
        if (header_size < 0x64 || header[0x27] == 0 || header[0x27] > 4) return;
        uint64_t segment_total = 0;
        for (unsigned i = 0; i < header[0x27]; i++) {
            uint32_t segment_size = read_le32(header + 0x54 + i * 4u);
            if (segment_size == 0 || segment_size > NK_ISO_MAX_EXECUTABLE_BYTES ||
                segment_total > NK_ISO_MAX_EXECUTABLE_BYTES - segment_size) return;
            segment_total += segment_size;
        }
        out->kind = NK_ISO_EXEC_PSP_ENCRYPTED;
        return;
    }
    if (nk_iso_extent_is_zero_filled(reader, lba, size)) {
        out->kind = NK_ISO_EXEC_EMPTY_OR_ZERO;
    }
}

NkResult nk_iso_classify_executables(const char *iso_path,
                                     NkIsoExecutableReport *out_report) {
    if (!iso_path || !out_report) return NK_ERROR_GENERIC;
    memset(out_report, 0, sizeof(*out_report));
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return NK_ERROR_INVALID_ISO;

    nk_iso_classify_executable(reader, "PSP_GAME/SYSDIR/EBOOT.BIN",
                               &out_report->eboot);
    nk_iso_classify_executable(reader, "PSP_GAME/SYSDIR/BOOT.BIN",
                               &out_report->boot);
    nk_iso_reader_close(reader);

    if (out_report->eboot.kind == NK_ISO_EXEC_MIPS_ELF32) {
        out_report->selected = NK_ISO_EXEC_SELECTION_EBOOT;
        snprintf(out_report->selected_path, sizeof(out_report->selected_path),
                 "EBOOT.BIN");
    } else if ((out_report->eboot.kind == NK_ISO_EXEC_PSP_ENCRYPTED ||
                out_report->eboot.kind == NK_ISO_EXEC_EMPTY_OR_ZERO) &&
               out_report->boot.kind == NK_ISO_EXEC_MIPS_ELF32) {
        /* A zero-filled EBOOT.BIN is the placeholder prototype and development discs carry
         * beside their plain BOOT.BIN (tools/nk_core/iso_inspect.py has the same rule). */
        out_report->selected = NK_ISO_EXEC_SELECTION_BOOT;
        out_report->boot_fallback = true;
        snprintf(out_report->selected_path, sizeof(out_report->selected_path),
                 "BOOT.BIN");
    }
    return NK_OK;
}

NkResult nk_iso_extract_file(const char *iso_path, const char *disc_rel_path, const char *host_dest_path) {
    if (!iso_path || !disc_rel_path || !host_dest_path) return NK_ERROR_GENERIC;
    /* A device path is refused before the probe below opens it (#3337). */
    if (nk_shared_path_is_device(iso_path)) return NK_ERROR_INVALID_ISO;

    /* The path resolves through nk_iso_reader_open and the reader's lookup, so
       this route accepts exactly the images, directory sizes
       (NK_ISO_MAX_DIR_BYTES) and records the other readers accept. */
    FILE *probe = nk_fopen_utf8(iso_path, "rb");
    if (!probe) return NK_ERROR_FILE_NOT_FOUND;
    fclose(probe);
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return NK_ERROR_INVALID_ISO;

    uint32_t target_lba = 0;
    uint32_t target_size = 0;
    bool target_is_dir = false;
    NkResult found = nk_iso_reader_resolve(reader, disc_rel_path, &target_lba, &target_size,
                                           &target_is_dir);
    /* A directory is not a file: its extent is never written out as one. */
    if (found == NK_OK && target_is_dir) found = NK_ERROR_FILE_NOT_FOUND;
    if (found != NK_OK) {
        nk_iso_reader_close(reader);
        return found;
    }

    FILE *f_out = nk_fopen_utf8(host_dest_path, "wb");
    if (!f_out) {
        nk_iso_reader_close(reader);
        return NK_ERROR_IO;
    }

    /* A zero-length file is extracted as an empty file. Every byte of a
       non-empty one is read from inside its extent (nk_iso_read_extent_exact),
       and a short read or write fails the extraction. */
    uint8_t buf[8192];
    uint64_t offset = 0;
    bool copied = true;
    while (offset < target_size) {
        uint64_t left = (uint64_t)target_size - offset;
        uint32_t chunk = left < sizeof(buf) ? (uint32_t)left : (uint32_t)sizeof(buf);
        if (!nk_iso_read_extent_exact(reader, target_lba, target_size, offset, buf, chunk) ||
            fwrite(buf, 1, chunk, f_out) != chunk) {
            copied = false;
            break;
        }
        offset += chunk;
    }
    nk_iso_reader_close(reader);

    /* A close failure can be the first report of a write that never reached
       the disk, so it must fail the extraction rather than be discarded. A
       failed extraction leaves no partial file at host_dest_path. */
    bool close_failed = fclose(f_out) != 0;
    if (!copied || close_failed) {
        nk_remove_utf8(host_dest_path);
        return NK_ERROR_IO;
    }
    return NK_OK;
}

/* ------------------------------------------------------------------------- */
/* Native first-time setup payload walk                                      */

#define NK_ISO_STAGE_MAX_VISITED_DIRS 1024u
#define NK_ISO_STAGE_MAX_PATH 4096u
#define NK_ISO_STAGE_COPY_BYTES (64u * 1024u)
/* The walk's functions with path buffers of their own: inlined into it, as clang does at -O2,
   their frames would count once per folder level. */
#if defined(_MSC_VER)
#define NK_ISO_STAGE_NOINLINE __declspec(noinline)
#else
#define NK_ISO_STAGE_NOINLINE __attribute__((noinline))
#endif
#define NK_ISO_STAGE_MAX_CONTENT_ROOTS 16u
#define NK_ISO_STAGE_MAX_FILES 100000u
#define NK_ISO_STAGE_MAX_BYTES (1ull * 1024ull * 1024ull * 1024ull)

typedef struct {
    uint32_t lba;
    uint32_t size;
    bool is_directory;
    char name[256];
} NkIsoDirectoryEntry;

typedef bool (*NkIsoDirectoryEntryCallback)(const NkIsoDirectoryEntry *entry,
                                             void *userdata);

typedef struct {
    FILE *iso;
    uint64_t file_size;
    const char *host_root;
    NkIsoProgressCallback progress;
    void *progress_userdata;
    uint64_t bytes_complete;
    uint64_t bytes_total;
    size_t files_complete;
    size_t total_files;
    uint32_t visited_lbas[NK_ISO_STAGE_MAX_VISITED_DIRS];
    size_t visited_count;
    /* Bytes of the duplicate-named members compared so far in this pass
       (nk_iso_stage_extents_match), bounded by the image's size. */
    uint64_t duplicate_bytes;
    /* Why a member could not be written when that is not the disc's fault:
       NK_ERROR_PATH_TOO_LONG when its host path is past the host's limit,
       NK_ERROR_IO when a host directory or file cannot be made, written or
       closed, NK_ERROR_CANCELLED when the progress callback stopped the copy
       or the compare of duplicate-named members.
       Nested directory walks share this context, so the reason reaches
       nk_iso_extract_game from any depth. */
    NkResult write_failure;
    /* One buffer and one path for the whole stage: the walk calls itself once per folder
       level, and what each level adds must fit a small worker thread's stack. A level needs
       under 1 KB while NK_ISO_STAGE_NOINLINE keeps the large frames out of it. The buffer
       (NK_ISO_STAGE_COPY_BYTES, on the heap) copies a file; nk_iso_stage_finish frees it. */
    uint8_t *copy_buffer;
    /* The member being staged, '/'-separated below the host root, each name as it is stored.
       While a directory is checked and between its members, the directory itself. */
    char path[NK_ISO_STAGE_MAX_PATH];
} NkIsoStageContext;

typedef struct {
    const char *wanted_name;
    NkIsoDirectoryEntry found;
    bool found_any;
    bool conflict;
} NkIsoFindContext;

static bool nk_iso_stage_extent_valid(uint64_t file_size, uint32_t lba,
                                      uint32_t size) {
    uint64_t offset = (uint64_t)lba * SECTOR_SIZE;
    return offset <= file_size && (uint64_t)size <= file_size - offset;
}

/* Windows device base names: the portability rule tools/extract_xb.py applies to archive
 * members. Windows file-naming rules reserve these names, compared case-insensitively before
 * the first '.' and ignoring spaces just before it, so a host file under one is not portable;
 * on Windows 11 build 26300 (the build measured) a write to "NUL", "NUL.", "NUL " or "NUL  "
 * even succeeds while storing nothing. The rule applies on every host so a disc stages the same
 * way everywhere. Only names
 * the stager would turn into host entries are checked: staged members, files and directories
 * alike, and configured content roots. A device-named record elsewhere on the disc is never
 * written and does not refuse the disc. */
static bool nk_iso_stage_device_name(const uint8_t *name, size_t name_size) {
    static const char *const devices[] = {
        "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$",
        "COM0", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT0", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    };
    size_t base = 0;
    while (base < name_size && name[base] != '.') base++;
    while (base > 0 && name[base - 1] == ' ') base--;
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        size_t length = strlen(devices[i]);
        if (length != base) continue;
        size_t j = 0;
        while (j < length) {
            uint8_t c = name[j];
            if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 'a' + 'A');   /* ASCII fold only */
            if (c != (uint8_t)devices[i][j]) break;
            j++;
        }
        if (j == length) return true;
    }
    return false;
}

static bool nk_iso_stage_component_valid(const uint8_t *name, size_t name_size) {
    if (!name || name_size == 0) return false;
    /* "." and ".." name a folder itself and its parent. Win32 drops a name's trailing dots and
     * spaces, so there a name made only of dots and spaces (". ", ".. ", " ") names one of those
     * two, or nothing. Such a name is refused on every host, as nk_zip.c and
     * sr_vfs_is_safe_component refuse it. */
    size_t kept = name_size;
    while (kept > 0 && (name[kept - 1] == '.' || name[kept - 1] == ' ')) kept--;
    if (kept == 0) return false;
    for (size_t i = 0; i < name_size; i++) {
        uint8_t value = name[i];
        /* The second byte of a Shift-JIS pair is part of the character, a 0x5c no separator,
         * and is stored escaped (sr_vfs_host_name_from_disc). */
        if (i + 1u < name_size && sr_vfs_sjis_pair((const char *)name + i)) {
            i++;
            continue;
        }
        if (value == 0 || value < 0x20u || value == 0x7fu ||
            value == '/' || value == '\\' || value == '<' || value == '>' ||
            value == ':' || value == '"' || value == '|' || value == '?' ||
            value == '*') return false;
    }
    return true;
}

static bool nk_iso_stage_directory_records(FILE *iso, uint64_t file_size,
                                           uint32_t lba, uint32_t size,
                                           NkIsoDirectoryEntryCallback callback,
                                           void *userdata) {
    if (!iso || !callback || size == 0 || size > NK_ISO_MAX_DIR_BYTES ||
        !nk_iso_stage_extent_valid(file_size, lba, size)) return false;
    uint8_t *buffer = (uint8_t *)malloc(size);
    if (!buffer) return false;
    uint64_t offset = (uint64_t)lba * SECTOR_SIZE;
    bool okay = nk_fseek64(iso, (int64_t)offset, SEEK_SET) == 0 &&
                fread(buffer, 1, size, iso) == size;
    size_t pos = 0;
    while (okay && pos < size) {
        uint8_t record_length = buffer[pos];
        if (record_length == 0) {
            size_t next_sector = ((pos / SECTOR_SIZE) + 1u) * SECTOR_SIZE;
            if (next_sector <= pos) {
                okay = false;
                break;
            }
            pos = next_sector;
            continue;
        }
        if (record_length < 34u || record_length > size - pos ||
            (pos % SECTOR_SIZE) + record_length > SECTOR_SIZE) {
            okay = false;
            break;
        }
        uint8_t name_length = buffer[pos + 32];
        if (name_length == 0 || 33u + name_length > record_length) {
            okay = false;
            break;
        }
        uint32_t extent_lba_le = read_le32(&buffer[pos + 2]);
        uint32_t extent_lba_be = read_be32(&buffer[pos + 6]);
        uint32_t extent_size_le = read_le32(&buffer[pos + 10]);
        uint32_t extent_size_be = read_be32(&buffer[pos + 14]);
        if (extent_lba_le != extent_lba_be || extent_size_le != extent_size_be ||
            !nk_iso_stage_extent_valid(file_size, extent_lba_le, extent_size_le)) {
            okay = false;
            break;
        }

        /* ISO9660 identifiers 0 and 1 are the directory's `.` and `..`
         * records. They are structural links, never payload components. */
        const uint8_t *name_bytes = &buffer[pos + 33];
        if (name_length != 1 || (name_bytes[0] != 0 && name_bytes[0] != 1)) {
            for (size_t i = 0; i < name_length; i++) {
                if (name_bytes[i] == 0) {
                    okay = false;
                    break;
                }
            }
            if (!okay) break;
            size_t component_length = nk_iso_name_without_version((const char *)name_bytes,
                                                                  name_length);
            /* An extensionless file keeps ECMA-119's separator ("DATA.;1"). One trailing
             * '.' is dropped, as nk_iso_reader_list and iso_inspect.py drop it, so the
             * member stages as DATA on every host rather than as "DATA." on POSIX. */
            if (component_length > 0 && name_bytes[component_length - 1] == '.') {
                component_length--;
            }
            if (component_length == 0|| component_length >= 256 ||
                !nk_iso_stage_component_valid(name_bytes, component_length)) {
                okay = false;
                break;
            }
            NkIsoDirectoryEntry entry;
            memset(&entry, 0, sizeof(entry));
            memcpy(entry.name, name_bytes, component_length);
            entry.name[component_length] = '\0';
            entry.lba = extent_lba_le;
            entry.size = extent_size_le;
            entry.is_directory = (buffer[pos + 25] & 0x02u) != 0;
            if (!callback(&entry, userdata)) {
                okay = false;
                break;
            }
        }
        pos += record_length;
    }
    free(buffer);
    return okay;
}

static bool nk_iso_stage_find_callback(const NkIsoDirectoryEntry *entry,
                                       void *userdata) {
    NkIsoFindContext *find = (NkIsoFindContext *)userdata;
    if (!find || !entry || strcasecmp(entry->name, find->wanted_name) != 0) return true;
    if (!find->found_any) {
        find->found = *entry;
        find->found_any = true;
    } else if (find->found.lba != entry->lba || find->found.size != entry->size ||
               find->found.is_directory != entry->is_directory) {
        find->conflict = true;
        return false;
    }
    return true;
}

static NkResult nk_iso_stage_find_child(FILE *iso, uint64_t file_size,
                                        uint32_t directory_lba,
                                        uint32_t directory_size,
                                        const char *name,
                                        NkIsoDirectoryEntry *out_entry) {
    if (!name || !out_entry) return NK_ERROR_GENERIC;
    NkIsoFindContext find;
    memset(&find, 0, sizeof(find));
    find.wanted_name = name;
    if (!nk_iso_stage_directory_records(iso, file_size, directory_lba,
                                        directory_size, nk_iso_stage_find_callback,
                                        &find)) {
        return NK_ERROR_INVALID_ISO;
    }
    if (!find.found_any) return NK_ERROR_FILE_NOT_FOUND;
    *out_entry = find.found;
    return NK_OK;
}

static bool nk_iso_stage_root_path_valid(const char *path) {
    if (!path || !path[0] || strlen(path) > 240u) return false;
    if (strcmp(path, ".") == 0) return true;
    const char *part = path;
    for (const char *p = path;; p++) {
        if (*p == '/' || *p == '\0') {
            size_t length = (size_t)(p - part);
            if (length == 0u || length >= 256u ||
                !nk_iso_stage_component_valid((const uint8_t *)part, length) ||
                nk_iso_stage_device_name((const uint8_t *)part, length)) return false;
            /* Win32 drops a trailing '.' or ' ', so "DATA." and "DATA " would stage into the
             * host folder of DATA while nk_iso_stage_root_paths_overlap, which compares
             * spellings, judged them apart. A root is spelled without them. */
            if (part[length - 1] == '.' || part[length - 1] == ' ') return false;
            for (size_t i = 0; i < length; i++) {
                if ((unsigned char)part[i] >= 0x80u) return false;
            }
            if (!*p) break;
            part = p + 1;
        }
    }
    return true;
}

static bool nk_iso_stage_root_paths_overlap(const char *a, const char *b) {
    if (strcmp(a, ".") == 0 || strcmp(b, ".") == 0) return true;
    size_t a_len = strlen(a), b_len = strlen(b);
    size_t common = a_len < b_len ? a_len : b_len;
    for (size_t i = 0; i < common; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    if (a_len == b_len) return true;
    return a_len < b_len ? b[common] == '/' : a[common] == '/';
}

static NkResult nk_iso_stage_find_root(FILE *iso, uint64_t file_size,
                                       const NkIsoDirectoryEntry *usrdir,
                                       const char *relative_path,
                                       NkIsoDirectoryEntry *out_entry) {
    if (!iso || !usrdir || !relative_path || !out_entry ||
        !nk_iso_stage_root_path_valid(relative_path)) return NK_ERROR_INVALID_ISO;
    if (strcmp(relative_path, ".") == 0) {
        *out_entry = *usrdir;
        return NK_OK;
    }
    uint32_t directory_lba = usrdir->lba;
    uint32_t directory_size = usrdir->size;
    const char *part = relative_path;
    for (;;) {
        const char *separator = strchr(part, '/');
        size_t length = separator ? (size_t)(separator - part) : strlen(part);
        char name[256];
        memcpy(name, part, length);
        name[length] = '\0';
        NkIsoDirectoryEntry child;
        NkResult result = nk_iso_stage_find_child(iso, file_size, directory_lba,
                                                   directory_size, name, &child);
        if (result != NK_OK) return result;
        if (!child.is_directory || child.size == 0) return NK_ERROR_INVALID_ISO;
        if (!separator) {
            *out_entry = child;
            return NK_OK;
        }
        directory_lba = child.lba;
        directory_size = child.size;
        part = separator + 1;
    }
}

static bool nk_iso_stage_host_root(const char *host_root, const char *relative,
                                   char *out_path, size_t out_size) {
    if (!host_root || !out_path || out_size == 0 ||
        !nk_iso_stage_root_path_valid(relative)) return false;
    if (strcmp(relative, ".") == 0) {
        size_t length = strlen(host_root);
        if (length >= out_size) return false;
        memcpy(out_path, host_root, length + 1u);
        return true;
    }
    int written = snprintf(out_path, out_size, "%s%c%s", host_root,
                           nk_platform_path_separator(), relative);
    if (written < 0 || (size_t)written >= out_size) return false;
    for (char *p = out_path + strlen(host_root) + 1u; *p; p++) {
        if (*p == '/' || *p == '\\') *p = nk_platform_path_separator();
    }
    return true;
}

/* Win32 drops trailing dots and spaces from a file name and matches names without regard to
 * ASCII letter case. A staged member lands on the host name that this normalization yields. The
 * ISO;version suffix is already gone from entry->name, so only these two rules remain. */
static size_t nk_iso_stage_host_name_length(const char *name, size_t length) {
    while (length > 0 && (name[length - 1] == '.' || name[length - 1] == ' ')) length--;
    return length;
}

/* The top-level host names the stager keeps for itself: the staged EBOOT.BIN, and EXTRACTED,
 * where the player writes its staging record and the decrypted PRXs the runtime loads as
 * modules (setup_staging.c; SR_MODULE_DIR in nk_launch.c) (#3621). A disc member staged under
 * either name would replace that file or be replaced by it. Returns the reserved name that
 * `name` (`length` bytes) is stored as on Win32 (any case, trailing dots or spaces), or NULL. */
static const char *nk_iso_stage_reserved_name(const char *name, size_t length) {
    static const char *const reserved[] = { "EBOOT.BIN", "EXTRACTED" };
    length = nk_iso_stage_host_name_length(name, length);
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
        if (length == strlen(reserved[i]) && strncasecmp(name, reserved[i], length) == 0)
            return reserved[i];
    }
    return NULL;
}

/* A configured content root's first component is a top-level host entry beside the staged
 * EBOOT.BIN. Refuse one that names a reserved top-level entry before a directory is created
 * there. */
static bool nk_iso_stage_root_names_reserved(const char *path) {
    const char *reserved = nk_iso_stage_reserved_name(path, strcspn(path, "/"));
    if (!reserved) return false;
    fprintf(stderr, "[STAGE_RESERVED_NAME] A configured content root would be staged as %s, "
            "which setup keeps for its own files. Nothing was written.\n", reserved);
    return true;
}

#define NK_ISO_STAGE_NAME_BYTES 256u
typedef char NkIsoStageName[NK_ISO_STAGE_NAME_BYTES];

/* Orders two member names by their host spelling, so equal host names sort next to each other. */
static int nk_iso_stage_name_compare(const void *left, const void *right) {
    const char *a = (const char *)left;
    const char *b = (const char *)right;
    size_t a_length = nk_iso_stage_host_name_length(a, strlen(a));
    size_t b_length = nk_iso_stage_host_name_length(b, strlen(b));
    size_t common = a_length < b_length ? a_length : b_length;
    for (size_t i = 0; i < common; i++) {
        unsigned char x = (unsigned char)a[i];
        unsigned char y = (unsigned char)b[i];
        if (x >= 'a' && x <= 'z') x = (unsigned char)(x - 'a' + 'A');
        if (y >= 'a' && y <= 'z') y = (unsigned char)(y - 'a' + 'A');
        if (x != y) return x < y ? -1 : 1;
    }
    if (a_length == b_length) return 0;
    return a_length < b_length ? -1 : 1;
}

typedef struct {
    char name[NK_ISO_STAGE_NAME_BYTES];   /* as the disc spells it */
    char host[SR_VFS_HOST_NAME_CAP];      /* as it is stored; empty when no host can store it */
    uint32_t lba;
    uint32_t size;
    bool is_directory;
    size_t ordinal;
} NkIsoStageMember;

typedef struct {
    NkIsoStageMember *members;
    size_t count;
    size_t capacity;
    bool out_of_memory;
} NkIsoStageMemberList;

static bool nk_iso_stage_member_add(const NkIsoDirectoryEntry *entry, void *userdata) {
    NkIsoStageMemberList *list = (NkIsoStageMemberList *)userdata;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2u : 32u;
        NkIsoStageMember *grown =
            (NkIsoStageMember *)realloc(list->members, capacity * sizeof(*grown));
        if (!grown) {
            list->out_of_memory = true;
            return false;
        }
        list->members = grown;
        list->capacity = capacity;
    }
    NkIsoStageMember *member = &list->members[list->count];
    snprintf(member->name, sizeof(member->name), "%s", entry->name);
    if (!sr_vfs_host_name_from_disc(entry->name, member->host)) member->host[0] = '\0';
    member->lba = entry->lba;
    member->size = entry->size;
    member->is_directory = entry->is_directory;
    member->ordinal = list->count;
    list->count++;
    return true;
}

/* Orders members by host spelling, then by record order, so the first member of each group of
 * colliding names is the one that is kept. */
static int nk_iso_stage_member_compare(const void *left, const void *right) {
    const NkIsoStageMember *a = (const NkIsoStageMember *)left;
    const NkIsoStageMember *b = (const NkIsoStageMember *)right;
    int order = nk_iso_stage_name_compare(a->host, b->host);
    if (order != 0) return order;
    return a->ordinal < b->ordinal ? -1 : (a->ordinal > b->ordinal ? 1 : 0);
}

/* How many compared bytes pass between two calls of the progress callback. */
#define NK_ISO_STAGE_COMPARE_POLL_BYTES (64u * 1024u)

/* Whether two file members of one directory hold the same bytes, through *match. Members of
 * different sizes differ and members that name one extent match, both without a read. Any other
 * pair is read, so its size is first charged against the image's size: the members of
 * directories that are each staged once, at extents that do not overlap, cannot total more than
 * the image, and a disc past that is refused by name. The
 * progress callback is polled before the read and every NK_ISO_STAGE_COMPARE_POLL_BYTES, under
 * kept_path, the member the pair would be staged through. Returns NK_ERROR_IO when a read
 * fails and NK_ERROR_CANCELLED when the callback stops the compare. */
static NkResult nk_iso_stage_extents_match(NkIsoStageContext *stage, const char *kept_path,
                                           const NkIsoStageMember *a,
                                           const NkIsoStageMember *b, bool *match) {
    *match = false;
    if (a->size != b->size) return NK_OK;
    if (a->lba == b->lba) {
        *match = true;
        return NK_OK;
    }
    if (b->size > stage->file_size - stage->duplicate_bytes) {
        fprintf(stderr, "[STAGE_DUPLICATE_LIMIT] Members that share a host name with an earlier "
                "member of their directory total more bytes than the disc image holds: "
                "extents overlap, or a directory is staged more than once. Nothing was "
                "written.\n");
        return NK_ERROR_INVALID_ISO;
    }
    stage->duplicate_bytes += b->size;
    uint64_t left = (uint64_t)a->lba * SECTOR_SIZE;
    uint64_t right = (uint64_t)b->lba * SECTOR_SIZE;
    uint8_t left_buf[4096];
    uint8_t right_buf[4096];
    uint32_t remaining = a->size;
    uint32_t until_poll = 0;
    while (remaining > 0) {
        if (until_poll == 0) {
            if (stage->progress &&
                !stage->progress(kept_path, stage->bytes_complete, stage->bytes_total,
                                 stage->files_complete, stage->total_files,
                                 stage->progress_userdata)) {
                stage->write_failure = NK_ERROR_CANCELLED;
                return NK_ERROR_CANCELLED;
            }
            until_poll = NK_ISO_STAGE_COMPARE_POLL_BYTES;
        }
        size_t chunk = remaining < sizeof(left_buf) ? (size_t)remaining : sizeof(left_buf);
        if (nk_fseek64(stage->iso, (int64_t)left, SEEK_SET) != 0 ||
            fread(left_buf, 1, chunk, stage->iso) != chunk ||
            nk_fseek64(stage->iso, (int64_t)right, SEEK_SET) != 0 ||
            fread(right_buf, 1, chunk, stage->iso) != chunk) return NK_ERROR_IO;
        if (memcmp(left_buf, right_buf, chunk) != 0) return NK_OK;
        left += chunk;
        right += chunk;
        remaining -= (uint32_t)chunk;
        until_poll -= chunk < until_poll ? (uint32_t)chunk : until_poll;
    }
    *match = true;
    return NK_OK;
}

static const char *nk_iso_stage_collision_kind(const char *a, const char *b) {
    if (strcmp(a, b) == 0) return "identical once the ;version suffix is removed";
    if (strcasecmp(a, b) == 0) return "differing only in letter case";
    return "differing only in trailing dots or spaces, possibly also in letter case";
}

/* A member's path below the staging root, for a diagnostic: "<prefix>/<name>", or the name alone
 * under the "." root. The prefix is a stored path, the name the disc's own. Bytes outside
 * printable ASCII are written as \xHH, so a name prints as the disc spells it and never as
 * terminal control. */
static void nk_iso_stage_member_label(const char *relative_prefix, const char *name, char *out,
                                      size_t out_size) {
    size_t used = 0;
    out[0] = '\0';
    char prefix[NK_ISO_STAGE_MAX_PATH];
    snprintf(prefix, sizeof(prefix), "%s", relative_prefix);
    sr_vfs_disc_path_from_host(prefix);
    const char *parts[3] = { prefix, prefix[0] ? "/" : "", name };
    for (size_t p = 0; p < 3; p++) {
        for (const unsigned char *c = (const unsigned char *)parts[p]; *c; c++) {
            int written = *c >= 0x20u && *c < 0x7fu
                ? snprintf(out + used, out_size - used, "%c", (char)*c)
                : snprintf(out + used, out_size - used, "\\x%02X", (unsigned)*c);
            if (written < 0 || (size_t)written >= out_size - used) return;
            used += (size_t)written;
        }
    }
}

/* bsearch over members sorted by nk_iso_stage_member_compare: any member whose host name equals
 * the key. */
static int nk_iso_stage_member_find(const void *key, const void *member) {
    return nk_iso_stage_name_compare(key, ((const NkIsoStageMember *)member)->host);
}

/* Two rules that keep every member its own host file, on every host. The names compared are the
 * stored ones (sr_vfs_host_name_from_disc): a disc name outside ASCII is stored under an ASCII
 * name made from its bytes, so no host folds or normalizes two of them into one (#3572).
 * - A stored name fits a host file name, with room for the ".d" of an archive's folder. A
 *   longer one is refused, never cut.
 * - An XB archive unpacks into "<archive>.d" beside it (nk_xb_is_archive_name), a folder this
 *   check would never see. A member of that host name is refused, or the folder would hold the
 *   archive's members and the disc's own, each able to replace the other (#3422).
 * Both name the members involved and refuse before anything is written. */
static NkResult nk_iso_stage_check_staged_names(const char *relative_prefix,
                                                const NkIsoStageMemberList *list) {
    char first[2 * NK_ISO_STAGE_MAX_PATH], second[2 * NK_ISO_STAGE_MAX_PATH];
    for (size_t i = 0; i < list->count; i++) {
        const NkIsoStageMember *member = &list->members[i];
        const size_t folder_suffix =
            !member->is_directory && nk_xb_is_archive_name(member->name) ? 2u : 0u;
        if (member->host[0] && strlen(member->host) + folder_suffix <= SR_VFS_HOST_NAME_LEN)
            continue;
        nk_iso_stage_member_label(relative_prefix, member->name, first, sizeof(first));
        fprintf(stderr, "[STAGE_NAME_TOO_LONG] %s: this name holds bytes outside ASCII, and the "
                "ASCII name it would be stored under is longer than a file name can be (%d "
                "characters). Nothing was written.\n", first, SR_VFS_HOST_NAME_LEN);
        return NK_ERROR_INVALID_ISO;
    }
    for (size_t i = 0; i < list->count; i++) {
        const NkIsoStageMember *archive = &list->members[i];
        if (archive->is_directory || !nk_xb_is_archive_name(archive->name)) continue;
        char folder[NK_ISO_STAGE_NAME_BYTES + 2u];
        snprintf(folder, sizeof(folder), "%s.d", archive->host);
        const NkIsoStageMember *other = (const NkIsoStageMember *)bsearch(
            folder, list->members, list->count, sizeof(list->members[0]),
            nk_iso_stage_member_find);
        if (!other) continue;
        nk_iso_stage_member_label(relative_prefix, archive->name, first, sizeof(first));
        nk_iso_stage_member_label(relative_prefix, other->name, second, sizeof(second));
        fprintf(stderr, "[STAGE_XB_FOLDER_COLLISION] %s and %s: the archive would unpack into "
                "a folder with the same host name as that %s. Nothing was written.\n",
                first, second, other->is_directory ? "directory" : "file");
        return NK_ERROR_INVALID_ISO;
    }
    return NK_OK;
}

typedef struct {
    bool *drop;     /* per member in record order: a byte-identical duplicate to skip */
    size_t count;   /* members in the directory, the length of drop */
} NkIsoStageDrops;

/* Members of one directory must map to distinct host names, or be byte-identical duplicates.
 * Win32 matches names without regard to ASCII letter case and drops trailing dots and spaces, so
 * members that normalize alike share one host file. Such a group is refused before anything is
 * written, unless every later member is a file whose bytes equal the group's first member. Those
 * duplicates are staged once, through the first member. The check reads the directory before any
 * of its members is written and runs for every directory the walk enters, at every depth; how much
 * it may read, and where a cancel reaches it, is nk_iso_stage_extents_match's rule.
 * Diagnostics name the kind of collision only, never the members. */
static NK_ISO_STAGE_NOINLINE NkResult nk_iso_stage_check_host_names(NkIsoStageContext *stage,
                                              const char *relative_prefix, uint32_t lba,
                                              uint32_t size, NkIsoStageDrops *out) {
    out->drop = NULL;
    out->count = 0;
    NkIsoStageMemberList list;
    memset(&list, 0, sizeof(list));
    if (!nk_iso_stage_directory_records(stage->iso, stage->file_size, lba, size,
                                        nk_iso_stage_member_add, &list)) {
        free(list.members);
        return list.out_of_memory ? NK_ERROR_OUT_OF_MEMORY : NK_ERROR_INVALID_ISO;
    }
    NkResult result = NK_OK;
    if (list.count > 1) {
        qsort(list.members, list.count, sizeof(list.members[0]), nk_iso_stage_member_compare);
    }
    result = nk_iso_stage_check_staged_names(relative_prefix, &list);
    if (result == NK_OK && list.count > 1) {
        out->drop = (bool *)calloc(list.count, sizeof(bool));
        if (!out->drop) {
            result = NK_ERROR_OUT_OF_MEMORY;
        } else {
            out->count = list.count;
        }
    }
    for (size_t i = 0; result == NK_OK && list.count > 1 && i < list.count;) {
        size_t end = i + 1;
        while (end < list.count &&
               nk_iso_stage_name_compare(list.members[i].host, list.members[end].host) == 0) {
            end++;
        }
        const NkIsoStageMember *first = &list.members[i];
        char kept_path[NK_ISO_STAGE_MAX_PATH];
        int kept_written = relative_prefix[0]
            ? snprintf(kept_path, sizeof(kept_path), "%s/%s", relative_prefix, first->host)
            : snprintf(kept_path, sizeof(kept_path), "%s", first->host);
        /* The walk refuses a member whose path does not fit; until then it is reported under
         * its directory. */
        const char *kept = kept_written < 0 || (size_t)kept_written >= sizeof(kept_path)
            ? relative_prefix : kept_path;
        for (size_t k = i + 1; result == NK_OK && k < end; k++) {
            const NkIsoStageMember *other = &list.members[k];
            const char *kind = nk_iso_stage_collision_kind(first->name, other->name);
            if (first->is_directory || other->is_directory) {
                fprintf(stderr, "[STAGE_NAME_COLLISION] A directory would share a host name with "
                        "another member of its directory (%s). Nothing was written.\n", kind);
                result = NK_ERROR_INVALID_ISO;
                break;
            }
            bool match = false;
            result = nk_iso_stage_extents_match(stage, kept, first, other, &match);
            if (result != NK_OK) break;
            if (!match) {
                fprintf(stderr, "[STAGE_NAME_COLLISION] Two members of one directory would be "
                        "written to the same host file with different contents (%s). Nothing "
                        "was written.\n", kind);
                result = NK_ERROR_INVALID_ISO;
            } else {
                out->drop[other->ordinal] = true;
            }
        }
        i = end;
    }
    free(list.members);
    if (result != NK_OK) {
        free(out->drop);
        out->drop = NULL;
        out->count = 0;
    }
    return result;
}

typedef struct {
    NkIsoStageContext *stage;
    bool count_only;
    unsigned depth;
    size_t path_length;   /* this directory's part of stage->path */
    /* The directory being walked: byte-identical duplicates to skip, and the record count so far. */
    const bool *drop;
    size_t drop_count;
    size_t ordinal;
} NkIsoWalkContext;

static NkResult nk_iso_stage_walk_directory(NkIsoWalkContext *walk,
                                            uint32_t directory_lba,
                                            uint32_t directory_size,
                                            unsigned depth);

/* Names a member whose host file already exists under another of the host's names for it, and
 * that existing file by the name the host keeps for it (its last component only, never the
 * local path). */
static void nk_iso_stage_report_alias(const char *child_path, const char *host_path) {
    char label[2 * NK_ISO_STAGE_MAX_PATH];
    const char *own = strrchr(child_path, '/');
    char prefix[NK_ISO_STAGE_MAX_PATH];
    snprintf(prefix, sizeof(prefix), "%.*s", own ? (int)(own - child_path) : 0, child_path);
    own = own ? own + 1 : child_path;
    char own_disc[SR_VFS_HOST_NAME_CAP];
    nk_iso_stage_member_label(prefix, sr_vfs_disc_name_from_host(own, own_disc), label,
                              sizeof(label));
    char existing[NK_ISO_STAGE_MAX_PATH];
    const char *kept = NULL;
    if (nk_platform_real_path(host_path, existing, sizeof(existing))) {
        kept = existing + strlen(existing);
        while (kept > existing && kept[-1] != '/' && kept[-1] != '\\') kept--;
        if (!kept[0] || strcmp(kept, own) == 0) kept = NULL;
    }
    char kept_label[2 * NK_ISO_STAGE_MAX_PATH];
    char kept_disc[SR_VFS_HOST_NAME_CAP];
    if (kept) nk_iso_stage_member_label(prefix, sr_vfs_disc_name_from_host(kept, kept_disc),
                                        kept_label, sizeof(kept_label));
    fprintf(stderr, "[STAGE_HOST_NAME_ALIAS] %s and %s: this host stores both names as one file "
            "(an 8.3 short name or another host alias), so the earlier member was kept and "
            "staging stopped.\n", label, kept ? kept_label : "an earlier member of its directory");
}

/* Counts one file member, or writes it: stage->path under the host root. */
static NK_ISO_STAGE_NOINLINE bool nk_iso_stage_file(NkIsoStageContext *stage,
                                                    const NkIsoDirectoryEntry *entry,
                                                    bool count_only) {
    const char *child_path = stage->path;
    char host_path[NK_ISO_STAGE_MAX_PATH];
    int host_written = snprintf(host_path, sizeof(host_path), "%s%c%s",
                                stage->host_root, nk_platform_path_separator(),
                                child_path);
    const bool host_fits = host_written >= 0 && (size_t)host_written < sizeof(host_path);
    if (count_only) {
        /* An escaped name is up to three times as long as the disc's, so a path that holds one
         * is measured here, before anything is written. */
        if (strchr(child_path, '%') &&
            (!host_fits || nk_platform_path_exceeds_limit(host_path, false))) {
            stage->write_failure = NK_ERROR_PATH_TOO_LONG;
            return false;
        }
        if (stage->total_files >= NK_ISO_STAGE_MAX_FILES ||
            stage->total_files == SIZE_MAX ||
            stage->bytes_total > NK_ISO_STAGE_MAX_BYTES ||
            entry->size > NK_ISO_STAGE_MAX_BYTES - stage->bytes_total) return false;
        stage->total_files++;
        stage->bytes_total += entry->size;
        return true;
    }

    if (!host_fits) return false;
    char parent[NK_ISO_STAGE_MAX_PATH];
    snprintf(parent, sizeof(parent), "%s", host_path);
    char *last_slash = strrchr(parent, '/');
    char *last_backslash = strrchr(parent, '\\');
    if (last_backslash && (!last_slash || last_backslash > last_slash)) last_slash = last_backslash;
    if (!last_slash) return false;
    *last_slash = '\0';
    if (!nk_platform_mkdir_p_private(parent)) {
        stage->write_failure = nk_platform_path_exceeds_limit(parent, true)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO;
        return false;
    }

    /* Created only when nothing is there yet. The staging root starts empty and the checks above
     * give every member its own host name, so a file already at this name is one the host
     * aliases onto it, such as a Windows 8.3 short name ("LONGNA~1.BIN" for an earlier
     * "LONGNAME1.BIN"). That file is never truncated: the member is refused by name. */
    FILE *out = nk_platform_fopen_private(host_path, "wbx");
    if (!out) {
        if (errno == EEXIST && !nk_platform_dir_exists(host_path)) {
            nk_iso_stage_report_alias(child_path, host_path);
            return false;
        }
        stage->write_failure = nk_platform_path_exceeds_limit(host_path, false)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO;
        return false;
    }
    uint64_t source_offset = (uint64_t)entry->lba * SECTOR_SIZE;
    if (nk_fseek64(stage->iso, (int64_t)source_offset, SEEK_SET) != 0) {
        fclose(out);
        nk_remove_utf8(host_path);
        stage->write_failure = NK_ERROR_IO;
        return false;
    }
    uint32_t remaining = entry->size;
    /* Why the copy stopped, when it did: a read, write or close failure is
       NK_ERROR_IO (the extent was validated, so the disc is not at fault) and
       a progress callback returning false is NK_ERROR_CANCELLED, as for
       EBOOT.BIN (nk_iso.h). */
    NkResult failure = NK_OK;
    while (remaining > 0) {
        size_t requested = remaining < NK_ISO_STAGE_COPY_BYTES
            ? (size_t)remaining : NK_ISO_STAGE_COPY_BYTES;
        size_t read_count = fread(stage->copy_buffer, 1, requested, stage->iso);
        if (read_count == 0) {
            failure = NK_ERROR_IO;
            break;
        }
        size_t write_count = fwrite(stage->copy_buffer, 1, read_count, out);
        if (write_count != read_count) {
            failure = NK_ERROR_IO;
            break;
        }
        remaining -= (uint32_t)read_count;
        stage->bytes_complete += read_count;
        if (stage->progress &&
            !stage->progress(child_path, stage->bytes_complete, stage->bytes_total,
                             stage->files_complete, stage->total_files,
                             stage->progress_userdata)) {
            failure = NK_ERROR_CANCELLED;
            break;
        }
    }
    int close_failed = fclose(out) != 0;
    if (failure == NK_OK && close_failed) failure = NK_ERROR_IO;
    if (failure != NK_OK) {
        nk_remove_utf8(host_path);
        stage->write_failure = failure;
        return false;
    }
    stage->files_complete++;
    if (stage->progress &&
        !stage->progress(child_path, stage->bytes_complete, stage->bytes_total,
                         stage->files_complete, stage->total_files,
                         stage->progress_userdata)) {
        stage->write_failure = NK_ERROR_CANCELLED;
        return false;
    }
    return true;
}

/* Puts a member's stored name after the first `length` bytes of stage->path. Returns how many
 * bytes that added, 0 when the name or the path is too long. */
static NK_ISO_STAGE_NOINLINE size_t nk_iso_stage_append_name(NkIsoStageContext *stage,
                                                             size_t length, const char *name) {
    char host_name[SR_VFS_HOST_NAME_CAP];
    if (!sr_vfs_host_name_from_disc(name, host_name)) return 0;
    const size_t room = sizeof(stage->path) - length;
    int written = snprintf(stage->path + length, room, "%s%s", length ? "/" : "", host_name);
    return written < 0 || (size_t)written >= room ? 0 : (size_t)written;
}

static bool nk_iso_stage_walk_callback(const NkIsoDirectoryEntry *entry,
                                       void *userdata) {
    NkIsoWalkContext *walk = (NkIsoWalkContext *)userdata;
    if (!walk || !walk->stage || !entry) return false;
    NkIsoStageContext *stage = walk->stage;
    size_t ordinal = walk->ordinal++;
    /* Every staged member becomes a host file or directory under its stored name. The counting
     * pass walks the same records first, so a device-named member refuses the disc before
     * anything is written. */
    if (nk_iso_stage_device_name((const uint8_t *)entry->name, strlen(entry->name))) return false;
    const size_t written = nk_iso_stage_append_name(stage, walk->path_length, entry->name);
    if (written == 0) return false;
    /* Under the "." root a top-level member lands beside the staged EBOOT.BIN and setup's own
     * EXTRACTED folder. Win32 drops trailing dots and spaces, so "EBOOT.BIN." and "extracted "
     * name them too; refuse them in the counting pass, before anything is written (#3621). */
    if (walk->path_length == 0) {
        const char *reserved = nk_iso_stage_reserved_name(entry->name, strlen(entry->name));
        if (reserved) {
            if (walk->count_only)
                fprintf(stderr, "[STAGE_RESERVED_NAME] A disc member would be staged as %s, "
                        "which setup keeps for its own files. Nothing was written.\n", reserved);
            return false;
        }
    }
    bool okay;
    if (walk->drop && ordinal < walk->drop_count && walk->drop[ordinal]) {
        /* A byte-identical duplicate of an earlier member is staged once, through that member, so
         * it is neither counted nor written here. The directory check already compared its bytes. */
        okay = true;
    } else if (entry->is_directory) {
        NkIsoWalkContext child = *walk;
        child.path_length = walk->path_length + written;
        child.depth = walk->depth + 1u;
        okay = nk_iso_stage_walk_directory(&child, entry->lba, entry->size, child.depth) == NK_OK;
    } else {
        okay = nk_iso_stage_file(stage, entry, walk->count_only);
    }
    stage->path[walk->path_length] = '\0';
    return okay;
}

static NkResult nk_iso_stage_walk_directory(NkIsoWalkContext *walk,
                                            uint32_t directory_lba,
                                            uint32_t directory_size,
                                            unsigned depth) {
    if (!walk || !walk->stage || depth > NK_ISO_MAX_DEPTH || directory_size == 0) {
        return NK_ERROR_INVALID_ISO;
    }
    NkIsoStageContext *stage = walk->stage;
    for (size_t i = 0; i < stage->visited_count; i++) {
        if (stage->visited_lbas[i] == directory_lba) return NK_ERROR_INVALID_ISO;
    }
    if (stage->visited_count >= NK_ISO_STAGE_MAX_VISITED_DIRS) return NK_ERROR_INVALID_ISO;
    stage->visited_lbas[stage->visited_count++] = directory_lba;
    NkIsoStageDrops drops;
    NkResult names = nk_iso_stage_check_host_names(stage, stage->path,
                                                   directory_lba, directory_size, &drops);
    if (names != NK_OK) return names;
    walk->drop = drops.drop;
    walk->drop_count = drops.count;
    walk->ordinal = 0;
    bool okay = nk_iso_stage_directory_records(stage->iso, stage->file_size,
                                               directory_lba, directory_size,
                                               nk_iso_stage_walk_callback, walk);
    walk->drop = NULL;
    walk->drop_count = 0;
    free(drops.drop);
    if (okay) return NK_OK;
    return stage->write_failure != NK_OK ? stage->write_failure : NK_ERROR_INVALID_ISO;
}

/* Starts a walk at a content root ("." is the host root itself) and returns the length of its
 * path. nk_iso_stage_root_path_valid holds a root well under the path's size. */
static size_t nk_iso_stage_start_path(NkIsoStageContext *stage, const char *root) {
    (void)snprintf(stage->path, sizeof(stage->path), "%s", strcmp(root, ".") == 0 ? "" : root);
    return strlen(stage->path);
}

/* Ends a stage: closes the disc, frees the copy buffer and passes the result on. */
static NkResult nk_iso_stage_finish(NkIsoStageContext *stage, NkResult result) {
    fclose(stage->iso);
    free(stage->copy_buffer);
    stage->iso = NULL;
    stage->copy_buffer = NULL;
    return result;
}

NkResult nk_iso_extract_game(const char *iso_path, const char *host_root,
                             const char *const *loose_content_roots,
                             size_t loose_content_root_count,
                             NkIsoProgressCallback progress, void *userdata) {
    if (!iso_path || !host_root || !host_root[0] ||
        loose_content_root_count > NK_ISO_STAGE_MAX_CONTENT_ROOTS ||
        (loose_content_root_count != 0u && !loose_content_roots)) return NK_ERROR_GENERIC;
    for (size_t i = 0; i < loose_content_root_count; i++) {
        if (!nk_iso_stage_root_path_valid(loose_content_roots[i]) ||
            nk_iso_stage_root_names_reserved(loose_content_roots[i])) return NK_ERROR_INVALID_ISO;
        for (size_t previous = 0; previous < i; previous++) {
            if (nk_iso_stage_root_paths_overlap(loose_content_roots[i],
                                                loose_content_roots[previous]))
                return NK_ERROR_INVALID_ISO;
        }
    }
    /* A device path is refused before it is opened (#3337). */
    if (nk_shared_path_is_device(iso_path)) return NK_ERROR_INVALID_ISO;
    FILE *iso = nk_fopen_utf8(iso_path, "rb");
    if (!iso) return NK_ERROR_FILE_NOT_FOUND;
    if (nk_fseek64(iso, 0, SEEK_END) != 0) {
        fclose(iso);
        return NK_ERROR_IO;
    }
    int64_t raw_size = nk_ftell64(iso);
    if (raw_size <= 0 || nk_fseek64(iso, 0, SEEK_SET) != 0) {
        fclose(iso);
        return NK_ERROR_INVALID_ISO;
    }
    uint64_t file_size = (uint64_t)raw_size;
    uint8_t pvd[SECTOR_SIZE];
    if (file_size < (uint64_t)(PVD_SECTOR + 1) * SECTOR_SIZE ||
        nk_fseek64(iso, (int64_t)PVD_SECTOR * SECTOR_SIZE, SEEK_SET) != 0 ||
        fread(pvd, 1, sizeof(pvd), iso) != sizeof(pvd) ||
        pvd[0] != 0x01 || memcmp(&pvd[1], "CD001", 5) != 0) {
        fclose(iso);
        return NK_ERROR_INVALID_ISO;
    }

    uint32_t root_lba = read_le32(&pvd[158]);
    uint32_t root_size = read_le32(&pvd[166]);
    uint32_t root_lba_be = read_be32(&pvd[162]);
    uint32_t root_size_be = read_be32(&pvd[170]);
    if (root_lba != root_lba_be || root_size != root_size_be ||
        !nk_iso_stage_extent_valid(file_size, root_lba, root_size) ||
        root_size == 0 || root_size > NK_ISO_MAX_DIR_BYTES) {
        fclose(iso);
        return NK_ERROR_INVALID_ISO;
    }

    NkIsoDirectoryEntry psp_game = { 0 };
    NkIsoDirectoryEntry sysdir = { 0 };
    NkIsoDirectoryEntry usrdir = { 0 };
    NkIsoDirectoryEntry content_dirs[NK_ISO_STAGE_MAX_CONTENT_ROOTS] = {{0}};
    NkIsoDirectoryEntry eboot = { 0 };
    bool has_usrdir = false;
    bool content_found[NK_ISO_STAGE_MAX_CONTENT_ROOTS] = { false };
    NkResult result = nk_iso_stage_find_child(iso, file_size, root_lba,
                                              root_size, "PSP_GAME", &psp_game);
    if (result == NK_OK && (!psp_game.is_directory || psp_game.size == 0)) result = NK_ERROR_INVALID_ISO;
    if (result == NK_OK) result = nk_iso_stage_find_child(iso, file_size, psp_game.lba,
                                                           psp_game.size, "SYSDIR", &sysdir);
    if (result == NK_OK && (!sysdir.is_directory || sysdir.size == 0)) result = NK_ERROR_INVALID_ISO;
    if (result == NK_OK) result = nk_iso_stage_find_child(iso, file_size, sysdir.lba,
                                                           sysdir.size, "EBOOT.BIN", &eboot);
    if (result == NK_OK && (eboot.is_directory || eboot.size == 0)) result = NK_ERROR_INVALID_ISO;
    if (result == NK_OK && loose_content_root_count != 0u) {
        result = nk_iso_stage_find_child(iso, file_size, psp_game.lba,
                                         psp_game.size, "USRDIR", &usrdir);
        if (result == NK_ERROR_FILE_NOT_FOUND) {
            /* Profiles without a source user directory may still launch from EBOOT. */
            result = NK_OK;
        } else if (result == NK_OK) {
            if (!usrdir.is_directory || usrdir.size == 0) {
                result = NK_ERROR_INVALID_ISO;
            } else {
                has_usrdir = true;
            }
        }
    }
    if (result != NK_OK) {
        fclose(iso);
        return result;
    }

    if (eboot.size > NK_ISO_STAGE_MAX_BYTES) {
        fclose(iso);
        return NK_ERROR_INVALID_ISO;
    }

    NkIsoStageContext stage;
    memset(&stage, 0, sizeof(stage));
    stage.iso = iso;
    stage.file_size = file_size;
    stage.host_root = host_root;
    stage.progress = progress;
    stage.progress_userdata = userdata;
    stage.total_files = 1;
    stage.bytes_total = eboot.size;
    stage.copy_buffer = (uint8_t *)malloc(NK_ISO_STAGE_COPY_BYTES);
    if (!stage.copy_buffer) return nk_iso_stage_finish(&stage, NK_ERROR_OUT_OF_MEMORY);

    for (size_t i = 0; i < loose_content_root_count && result == NK_OK; i++) {
        if (!has_usrdir) break;
        result = nk_iso_stage_find_root(iso, file_size, &usrdir,
                                        loose_content_roots[i], &content_dirs[i]);
        if (result == NK_ERROR_FILE_NOT_FOUND) {
            result = NK_OK;
            continue;
        }
        if (result != NK_OK) break;
        content_found[i] = true;
        NkIsoWalkContext count_walk;
        memset(&count_walk, 0, sizeof(count_walk));
        count_walk.stage = &stage;
        count_walk.count_only = true;
        count_walk.depth = 1;
        count_walk.path_length = nk_iso_stage_start_path(&stage, loose_content_roots[i]);
        stage.visited_count = 0;
        result = nk_iso_stage_walk_directory(&count_walk, content_dirs[i].lba,
                                             content_dirs[i].size, 1);
    }
    if (result != NK_OK) {
        return nk_iso_stage_finish(&stage, result);
    }

    if (!nk_platform_mkdir_p_private(host_root)) {
        return nk_iso_stage_finish(&stage, nk_platform_path_exceeds_limit(host_root, true)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO);
    }
    for (size_t i = 0; i < loose_content_root_count; i++) {
        if (strcmp(loose_content_roots[i], ".") == 0) continue;
        char content_root[NK_ISO_STAGE_MAX_PATH];
        if (!nk_iso_stage_host_root(host_root, loose_content_roots[i],
                                    content_root, sizeof(content_root))) {
            return nk_iso_stage_finish(&stage, NK_ERROR_IO);
        }
        if (!nk_platform_mkdir_p_private(content_root)) {
            return nk_iso_stage_finish(&stage, nk_platform_path_exceeds_limit(content_root, true)
                ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO);
        }
    }
    char eboot_path[NK_ISO_STAGE_MAX_PATH];
    int eboot_written = snprintf(eboot_path, sizeof(eboot_path), "%s%cEBOOT.BIN",
                                 host_root, nk_platform_path_separator());
    if (eboot_written < 0 || (size_t)eboot_written >= sizeof(eboot_path)) {
        return nk_iso_stage_finish(&stage, NK_ERROR_IO);
    }
    FILE *eboot_out = nk_platform_fopen_private(eboot_path, "wb");
    if (!eboot_out) {
        return nk_iso_stage_finish(&stage, nk_platform_path_exceeds_limit(eboot_path, false)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO);
    }
    if (nk_fseek64(iso, (int64_t)eboot.lba * SECTOR_SIZE, SEEK_SET) != 0) {
        fclose(eboot_out);
        return nk_iso_stage_finish(&stage, NK_ERROR_IO);
    }
    uint32_t eboot_remaining = eboot.size;
    while (eboot_remaining > 0) {
        size_t requested = eboot_remaining < NK_ISO_STAGE_COPY_BYTES
            ? (size_t)eboot_remaining : NK_ISO_STAGE_COPY_BYTES;
        size_t read_count = fread(stage.copy_buffer, 1, requested, iso);
        if (read_count == 0 || fwrite(stage.copy_buffer, 1, read_count, eboot_out) != read_count) {
            fclose(eboot_out);
            nk_remove_utf8(eboot_path);
            return nk_iso_stage_finish(&stage, NK_ERROR_IO);
        }
        eboot_remaining -= (uint32_t)read_count;
        stage.bytes_complete += read_count;
        if (stage.progress && !stage.progress("EBOOT.BIN", stage.bytes_complete,
                                               stage.bytes_total, 0, stage.total_files,
                                               stage.progress_userdata)) {
            fclose(eboot_out);
            nk_remove_utf8(eboot_path);
            return nk_iso_stage_finish(&stage, NK_ERROR_CANCELLED);
        }
    }
    int eboot_close_failed = fclose(eboot_out) != 0;
    if (eboot_close_failed) {
        nk_remove_utf8(eboot_path);
        return nk_iso_stage_finish(&stage, NK_ERROR_IO);
    }
    stage.files_complete = 1;
    if (stage.progress && !stage.progress("EBOOT.BIN", stage.bytes_complete,
                                           stage.bytes_total, stage.files_complete,
                                           stage.total_files, stage.progress_userdata)) {
        return nk_iso_stage_finish(&stage, NK_ERROR_CANCELLED);
    }

    /* The extract pass compares the same duplicates again, under the same bound. */
    stage.duplicate_bytes = 0;
    for (size_t i = 0; i < loose_content_root_count && result == NK_OK; i++) {
        if (!content_found[i]) continue;
        NkIsoWalkContext extract_walk;
        memset(&extract_walk, 0, sizeof(extract_walk));
        extract_walk.stage = &stage;
        extract_walk.count_only = false;
        extract_walk.depth = 1;
        extract_walk.path_length = nk_iso_stage_start_path(&stage, loose_content_roots[i]);
        stage.visited_count = 0;
        result = nk_iso_stage_walk_directory(&extract_walk, content_dirs[i].lba,
                                             content_dirs[i].size, 1);
    }
    return nk_iso_stage_finish(&stage, result);
}
#endif /* NK_ISO_NO_PLAYER_EXTRAS */
