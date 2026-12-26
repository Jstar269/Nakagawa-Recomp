/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#endif

#include "nk_types.h"
#include "nk_iso.h"
#include "nk_xb.h"
#include "nk_title_manifest.h"
#include "nk_library.h"
#include "nk_input_profile.h"
#include "nk_cheats.h"
#include "nk_platform.h"
#include "prx_loader.h"
#include "pgf_api.h"
#include "pgd_api.h"
#include "archive_vfs.h"
#include "nk_psp_aes.h"
#include "nk_psp_amctrl.h"
#include "nk_psp_builtin_keys.h"
#include "nk_psp_container.h"
#include "nk_psp_ec.h"
#include "nk_psp_inflate.h"
#include "nk_psp_keystore.h"
#include "nk_psp_kirk.h"
#include "nk_psp_kle.h"
#include "nk_psp_lzrc.h"
#include "nk_psp_npumdimg.h"
#include "nk_psp_sha1.h"
#include "psp_seal_fixture.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The parser fuzz binary links the PGF object file but not the GE runtime. */
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_oor(uint32_t address, uint32_t value, int store) {
    (void)address; (void)value; (void)store;
    abort();
}

/* Scratch root for the files this test writes: the checkout's build/ by default, or
 * the BUILD_ROOT the Makefile passes as -DSR_SELFTEST_BUILD_ROOT, so a scratch run never
 * touches the checkout. */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

/* Bounded mock guest arena for PRX loader relocations and segment writes */
static uint8_t s_guest_arena[512 * 1024];

int sr_prx_guest_write(uint32_t guest_addr, const void *src, uint32_t n) {
    uint32_t base = 0x08800000u;
    if (guest_addr < base) return -1;
    uint64_t offset = (uint64_t)guest_addr - base;
    if (offset > sizeof(s_guest_arena) || (uint64_t)n > sizeof(s_guest_arena) - offset) {
        return -1;
    }
    if (src && n > 0) {
        memcpy(s_guest_arena + offset, src, n);
    }
    return 0;
}

/* Deterministic 64-bit PRNG (SplitMix64) */
static uint64_t s_rng_state = 0x5EEDF007CAFE1234ULL;

static inline uint64_t fuzz_rand64(void) {
    uint64_t z = (s_rng_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline uint32_t fuzz_rand32(void) {
    return (uint32_t)fuzz_rand64();
}

static uint32_t fuzz_pick(uint32_t low, uint32_t high) {
    return low + fuzz_rand32() % (high - low + 1u);
}

static void write_file_bytes(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (size > 0) {
        assert(fwrite(data, 1, size, f) == size);
    }
    fclose(f);
}

static void put16le(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32le(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t get32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The KL4E/KL3E header carries its copy length most-significant byte first. */
static void put32be(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put32_iso_both(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
    p[4] = (uint8_t)(value >> 24);
    p[5] = (uint8_t)(value >> 16);
    p[6] = (uint8_t)(value >> 8);
    p[7] = (uint8_t)value;
}

static void reset_guest_arena(void) {
    memset(s_guest_arena, 0xA5, sizeof(s_guest_arena));
}

static int guest_arena_is_guard(void) {
    for (size_t i = 0; i < sizeof(s_guest_arena); i++) {
        if (s_guest_arena[i] != 0xA5) return 0;
    }
    return 1;
}

/* After an accepted load, every arena byte that is no longer the guard lies inside one of the
 * segments the image reports, and every reported segment lies inside the arena: a loader that
 * wrote a segment to the wrong place and returned success fails here. */
static int guest_arena_writes_within_segments(const SrPrxImage *img) {
    const uint64_t base = 0x08800000u;
    if (img->nseg > SR_PRX_MAX_SEGMENTS) return 0;
    for (uint32_t s = 0; s < img->nseg; s++) {
        uint64_t start = img->segs[s].guest_addr;
        uint64_t end = start + img->segs[s].mem_size;
        if (img->segs[s].mem_size != 0 &&
            (start < base || end > base + sizeof(s_guest_arena))) return 0;
    }
    for (size_t i = 0; i < sizeof(s_guest_arena); i++) {
        if (s_guest_arena[i] == 0xA5) continue;
        uint64_t addr = base + i;
        int inside = 0;
        for (uint32_t s = 0; s < img->nseg && !inside; s++) {
            uint64_t start = img->segs[s].guest_addr;
            inside = addr >= start && addr < start + img->segs[s].mem_size;
        }
        if (!inside) return 0;
    }
    return 1;
}

/* Mutate buffer in-place with bit flips, truncations, inserts, deletions,
   and length/offset/integer boundary value corruptions. */
static void mutate_elf_field(uint8_t *data, size_t size);

/* An iteration count given in FUZZ_ITERS or --iters must be a whole number from 1 to 100000: a
 * value outside that, or a typo such as "5k", stops the run by name instead of running the
 * default depth under a passing banner. */
static unsigned parse_fuzz_iterations(const char *source, const char *text, unsigned fallback) {
    if (!text || !*text) return fallback;
    errno = 0;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (text[0] == '-' || errno != 0 || end == text || *end != '\0' || value == 0 ||
        value > 100000ul) {
        fprintf(stderr, "FUZZ_ITERS_INVALID: %s '%s' is not a whole number from 1 to 100000\n",
                source, text);
        exit(2);
    }
    return (unsigned)value;
}

/* An exact-size heap copy of a mutated input. The work buffer the mutations ran in can be larger
 * than the bytes the parser is given (a truncation or a deletion shrinks the length, not the
 * buffer), so the parser gets this copy, which ends at its length argument: a read past that
 * length leaves the allocation. An AddressSanitizer build (`make fuzz-parsers` on Linux and
 * macOS) traps it; a build without a sanitizer only catches a read that crashes. */
static uint8_t *fuzz_exact_copy(const uint8_t *data, size_t size) {
    uint8_t *copy = (uint8_t *)malloc(size);
    if (!copy && size == 0) copy = (uint8_t *)malloc(1u);
    assert(copy != NULL);
    if (size > 0) memcpy(copy, data, size);
    return copy;
}

static void mutate_buffer(uint8_t *data, size_t *size, size_t max_cap) {
    if (*size == 0) return;

    static const uint32_t interesting_u32[] = {
        0, 1, 2, 3, 4, 16, 32, 52, 64, 128, 255, 256, 512, 1024, 2048,
        0x7FFFu, 0x8000u, 0xFFFFu, 0x10000u,
        0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFEu, 0xFFFFFFFFu,
        0x08800000u, 0x08804000u, 0x0C000000u,
        (uint32_t)sizeof(s_guest_arena), (uint32_t)sizeof(s_guest_arena) + 1u
    };
    size_t num_interesting = sizeof(interesting_u32) / sizeof(interesting_u32[0]);

    unsigned ops = (fuzz_rand32() % 6u) + 1u;
    for (unsigned op = 0; op < ops; op++) {
        unsigned kind = fuzz_rand32() % 7u;
        if (kind == 0 && *size > 0) {
            /* Bit flip */
            size_t idx = fuzz_rand32() % *size;
            data[idx] ^= (uint8_t)(1u << (fuzz_rand32() % 8u));
        } else if (kind == 1 && *size > 0) {
            /* Random byte set */
            size_t idx = fuzz_rand32() % *size;
            data[idx] = (uint8_t)fuzz_rand32();
        } else if (kind == 2 && *size + 4 <= max_cap) {
            /* Byte insertion (1-4 bytes) */
            size_t count = (fuzz_rand32() % 4u) + 1u;
            size_t idx = fuzz_rand32() % (*size + 1u);
            memmove(data + idx + count, data + idx, *size - idx);
            for (size_t c = 0; c < count; c++) {
                data[idx + c] = (uint8_t)fuzz_rand32();
            }
            *size += count;
        } else if (kind == 3 && *size > 4) {
            /* Byte deletion / truncation */
            if (fuzz_rand32() % 4u == 0) {
                /* Truncate buffer */
                *size = (fuzz_rand32() % (*size));
            } else {
                size_t count = (fuzz_rand32() % 4u) + 1u;
                if (count >= *size) count = 1;
                size_t idx = fuzz_rand32() % (*size - count + 1u);
                memmove(data + idx, data + idx + count, *size - (idx + count));
                *size -= count;
            }
        } else if (kind == 4 && *size >= 4) {
            /* 32-bit integer / offset / length boundary injection */
            size_t idx = fuzz_rand32() % (*size - 3u);
            uint32_t val = interesting_u32[fuzz_rand32() % num_interesting];
            if (fuzz_rand32() % 2u) {
                val ^= (uint32_t)*size;
            }
            data[idx + 0] = (uint8_t)(val & 0xFFu);
            data[idx + 1] = (uint8_t)((val >> 8) & 0xFFu);
            data[idx + 2] = (uint8_t)((val >> 16) & 0xFFu);
            data[idx + 3] = (uint8_t)((val >> 24) & 0xFFu);
        } else if (kind == 5 && *size >= 2) {
            /* 16-bit integer boundary injection */
            size_t idx = fuzz_rand32() % (*size - 1u);
            uint16_t val = (uint16_t)interesting_u32[fuzz_rand32() % num_interesting];
            data[idx + 0] = (uint8_t)(val & 0xFFu);
            data[idx + 1] = (uint8_t)((val >> 8) & 0xFFu);
        } else if (kind == 6 && *size > 0) {
            /* Zero-fill or 0xFF-fill a small run */
            size_t run_len = (fuzz_rand32() % 16u) + 1u;
            size_t idx = fuzz_rand32() % *size;
            if (idx + run_len > *size) run_len = *size - idx;
            uint8_t fill = (fuzz_rand32() % 2u) ? 0x00u : 0xFFu;
            memset(data + idx, fill, run_len);
        }
    }
}

/* -----------------------------------------------------------------------------
 * 1. PARAM.SFO Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static size_t build_param_sfo(uint8_t *buf, size_t buf_cap) {
    assert(buf_cap >= 256);
    memset(buf, 0, buf_cap);

    /* PSF v1.1 Header (20 bytes) */
    buf[0] = 0x00; buf[1] = 'P'; buf[2] = 'S'; buf[3] = 'F';
    buf[4] = 0x01; buf[5] = 0x01; buf[6] = 0x00; buf[7] = 0x00;

    uint32_t key_table_off = 20u + 3u * 16u; /* 68 */
    const char *k0 = "DISC_ID";
    const char *k1 = "TITLE";
    const char *k2 = "DISC_VERSION";

    size_t k0_len = strlen(k0) + 1;
    size_t k1_len = strlen(k1) + 1;
    size_t k2_len = strlen(k2) + 1;

    uint32_t data_table_off = key_table_off + (uint32_t)(k0_len + k1_len + k2_len);
    /* Align data table to 4 bytes */
    data_table_off = (data_table_off + 3u) & ~3u;

    buf[8] = (uint8_t)key_table_off;
    buf[9] = (uint8_t)(key_table_off >> 8);
    buf[12] = (uint8_t)data_table_off;
    buf[13] = (uint8_t)(data_table_off >> 8);
    buf[16] = 3; /* entry count */

    const char *v0 = "TEST00001";
    const char *v1 = "Fuzz Test Title";
    const char *v2 = "1.00";

    uint32_t v0_len = (uint32_t)strlen(v0) + 1;
    uint32_t v1_len = (uint32_t)strlen(v1) + 1;
    uint32_t v2_len = (uint32_t)strlen(v2) + 1;

    /* Entry 0: DISC_ID */
    uint16_t key0_off = 0;
    buf[20] = (uint8_t)key0_off;
    buf[22] = 0x04; buf[23] = 0x02; /* fmt: UTF-8 string (0x0204) */
    buf[24] = (uint8_t)v0_len;
    buf[28] = 16; /* max len */
    buf[32] = 0;  /* data offset */

    /* Entry 1: TITLE */
    uint16_t key1_off = (uint16_t)k0_len;
    buf[36] = (uint8_t)key1_off;
    buf[38] = 0x04; buf[39] = 0x02;
    buf[40] = (uint8_t)v1_len;
    buf[44] = 64;
    buf[48] = (uint8_t)v0_len;

    /* Entry 2: DISC_VERSION */
    uint16_t key2_off = (uint16_t)(k0_len + k1_len);
    buf[52] = (uint8_t)key2_off;
    buf[54] = 0x04; buf[55] = 0x02;
    buf[56] = (uint8_t)v2_len;
    buf[60] = 16;
    buf[64] = (uint8_t)(v0_len + v1_len);

    /* Key table */
    memcpy(buf + key_table_off, k0, k0_len);
    memcpy(buf + key_table_off + k0_len, k1, k1_len);
    memcpy(buf + key_table_off + k0_len + k1_len, k2, k2_len);

    /* Data table */
    memcpy(buf + data_table_off, v0, v0_len);
    memcpy(buf + data_table_off + v0_len, v1, v1_len);
    memcpy(buf + data_table_off + v0_len + v1_len, v2, v2_len);

    return (size_t)data_table_off + v0_len + v1_len + v2_len;
}

static void test_fuzz_param_sfo(unsigned iters) {
    printf("[FUZZ] Testing PARAM.SFO in-memory parser (%u iterations)...\n", iters);
    fflush(stdout);

    uint8_t seed[512];
    size_t seed_size = build_param_sfo(seed, sizeof(seed));
    assert(seed_size > 0 && seed_size < sizeof(seed));

    /* Verify seed parses cleanly */
    NkIsoMetadata base_meta;
    memset(&base_meta, 0, sizeof(base_meta));
    assert(nk_iso_parse_sfo_buffer(seed, seed_size, &base_meta));
    assert(strcmp(base_meta.disc_id, "TEST00001") == 0);
    assert(strcmp(base_meta.title_name, "Fuzz Test Title") == 0);
    assert(strcmp(base_meta.disc_version, "1.00") == 0);

    uint8_t mutated[1024];
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(mutated, seed, seed_size);
        size_t cur_size = seed_size;
        mutate_buffer(mutated, &cur_size, sizeof(mutated));

        NkIsoMetadata meta;
        memset(&meta, 0, sizeof(meta));
        uint8_t *exact = fuzz_exact_copy(mutated, cur_size);
        if (nk_iso_parse_sfo_buffer(exact, cur_size, &meta)) {
            /* Every string an accepted SFO fills ends inside its field. */
            assert(memchr(meta.disc_id, 0, sizeof(meta.disc_id)) != NULL);
            assert(memchr(meta.title_name, 0, sizeof(meta.title_name)) != NULL);
            assert(memchr(meta.disc_version, 0, sizeof(meta.disc_version)) != NULL);
            assert(memchr(meta.sfo_disc_id, 0, sizeof(meta.sfo_disc_id)) != NULL);
            assert(memchr(meta.volume_id, 0, sizeof(meta.volume_id)) != NULL);
            assert(memchr(meta.error_message, 0, sizeof(meta.error_message)) != NULL);
            accepted++;
        }
        free(exact);
    }
    printf("[FUZZ] PARAM.SFO completed: %u/%u accepted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 2. ISO9660 Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static size_t append_iso_record(uint8_t *record, const void *name, size_t name_len,
                                uint32_t lba, uint32_t size, bool is_dir) {
    size_t rec_len = 33 + name_len + ((name_len & 1u) == 0 ? 1u : 0u);
    memset(record, 0, rec_len);
    record[0] = (uint8_t)rec_len;
    /* LBA both-endian */
    record[2] = (uint8_t)lba;
    record[3] = (uint8_t)(lba >> 8);
    record[4] = (uint8_t)(lba >> 16);
    record[5] = (uint8_t)(lba >> 24);
    record[6] = (uint8_t)(lba >> 24);
    record[7] = (uint8_t)(lba >> 16);
    record[8] = (uint8_t)(lba >> 8);
    record[9] = (uint8_t)lba;
    /* Size both-endian */
    record[10] = (uint8_t)size;
    record[11] = (uint8_t)(size >> 8);
    record[12] = (uint8_t)(size >> 16);
    record[13] = (uint8_t)(size >> 24);
    record[14] = (uint8_t)(size >> 24);
    record[15] = (uint8_t)(size >> 16);
    record[16] = (uint8_t)(size >> 8);
    record[17] = (uint8_t)size;
    record[25] = is_dir ? 2u : 0u;
    record[28] = 1;
    record[31] = 1;
    record[32] = (uint8_t)name_len;
    memcpy(record + 33, name, name_len);
    return rec_len;
}

static size_t build_fuzz_iso(uint8_t *buf, size_t cap) {
    const size_t sector_size = 2048;
    const size_t total_sectors = 19;
    const size_t total_bytes = total_sectors * sector_size;
    assert(cap >= total_bytes);
    memset(buf, 0, total_bytes);

    /* Sector 16: Primary Volume Descriptor (PVD) */
    uint8_t *pvd = buf + 16u * sector_size;
    pvd[0] = 0x01;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    memcpy(pvd + 40, "FUZZ_ISO_VOLUME                 ", 32);

    /* Root directory extent is sector 17, size 2048 */
    pvd[158] = 17; pvd[159] = 0; pvd[160] = 0; pvd[161] = 0;
    pvd[162] = 0; pvd[163] = 0; pvd[164] = 0; pvd[165] = 17;
    pvd[166] = 0x00; pvd[167] = 0x08; pvd[168] = 0; pvd[169] = 0;
    pvd[170] = 0; pvd[171] = 0; pvd[172] = 0x08; pvd[173] = 0x00;

    /* Root directory record embedded in PVD at offset 156 */
    const uint8_t dot = 0;
    append_iso_record(pvd + 156, &dot, 1, 17, 2048, true);

    /* Sector 17: Root directory */
    uint8_t *root = buf + 17u * sector_size;
    const uint8_t dotdot = 1;
    size_t off = 0;
    off += append_iso_record(root + off, &dot, 1, 17, 2048, true);
    off += append_iso_record(root + off, &dotdot, 1, 17, 2048, true);
    off += append_iso_record(root + off, "PSP_GAME", 8, 17, 2048, true);

    /* SFO in sector 18 */
    uint8_t sfo_temp[512];
    size_t sfo_size = build_param_sfo(sfo_temp, sizeof(sfo_temp));
    append_iso_record(root + off, "PARAM.SFO;1", 11, 18, (uint32_t)sfo_size, false);

    /* Sector 18: PARAM.SFO content */
    memcpy(buf + 18u * sector_size, sfo_temp, sfo_size);

    return total_bytes;
}

static void test_fuzz_iso(unsigned iters) {
    printf("[FUZZ] Testing ISO9660 filesystem parser (%u iterations)...\n", iters);
    fflush(stdout);

    size_t cap = 20 * 2048;
    uint8_t *seed = (uint8_t *)malloc(cap);
    uint8_t *mutated = (uint8_t *)malloc(cap * 2);
    assert(seed && mutated);

    size_t seed_size = build_fuzz_iso(seed, cap);
    const char *iso_path = SR_SELFTEST_BUILD_ROOT "/fuzz_test_temp.iso";

    write_file_bytes(iso_path, seed, seed_size);

    /* Verify valid seed */
    NkIsoMetadata base_meta;
    memset(&base_meta, 0, sizeof(base_meta));
    assert(nk_iso_inspect(iso_path, &base_meta) == NK_OK);
    assert(strcmp(base_meta.disc_id, "TEST00001") == 0);

    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    assert(reader != NULL);
    uint32_t lba = 0, sz = 0;
    bool is_dir = false;
    assert(nk_iso_reader_lookup(reader, "PARAM.SFO", &lba, &sz, &is_dir) == 0);
    assert(lba == 18);
    nk_iso_reader_close(reader);

    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(mutated, seed, seed_size);
        size_t cur_size = seed_size;
        mutate_buffer(mutated, &cur_size, cap * 2);

        write_file_bytes(iso_path, mutated, cur_size);

        NkIsoMetadata meta;
        memset(&meta, 0, sizeof(meta));
        if (nk_iso_inspect(iso_path, &meta) == NK_OK) {
            accepted++;
        }

        reader = nk_iso_reader_open(iso_path);
        if (reader) {
            uint32_t test_lba = 0, test_sz = 0;
            bool test_is_dir = false;
            nk_iso_reader_lookup(reader, "PARAM.SFO", &test_lba, &test_sz, &test_is_dir);
            nk_iso_reader_lookup(reader, "PSP_GAME/PARAM.SFO", &test_lba, &test_sz, &test_is_dir);
            nk_iso_reader_lookup(reader, "NONEXISTENT", &test_lba, &test_sz, &test_is_dir);

            NkIsoDirEntry de;
            nk_iso_reader_list(reader, "", 0, &de);
            nk_iso_reader_list(reader, "PSP_GAME", 0, &de);

            uint8_t read_buf[2048];
            (void)nk_iso_reader_read(reader, 16, 0, read_buf, sizeof(read_buf));
            nk_iso_reader_close(reader);
        }
    }

    remove(iso_path);
    free(seed);
    free(mutated);
    printf("[FUZZ] ISO9660 completed: %u/%u inspected OK, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

static size_t build_fuzz_elf(uint8_t *buf, size_t cap) {
    assert(cap >= 256);
    memset(buf, 0, cap);
    memcpy(buf, "\x7F" "ELF", 4);
    buf[4] = 1;
    buf[5] = 1;
    buf[6] = 1;
    put16le(buf + 16, 1u);
    put16le(buf + 18, 8u);
    put32le(buf + 20, 1u);
    put32le(buf + 24, 0x08800000u);
    put32le(buf + 28, 52u);
    put32le(buf + 32, 160u);
    put16le(buf + 40, 52u);
    put16le(buf + 42, 32u);
    put16le(buf + 44, 1u);
    put16le(buf + 46, 40u);
    put16le(buf + 48, 1u);
    uint8_t *ph = buf + 52;
    put32le(ph + 0, 1u);
    put32le(ph + 4, 84u);
    put32le(ph + 8, 0x08800000u);
    put32le(ph + 12, 0x08800000u);
    put32le(ph + 16, 4u);
    put32le(ph + 20, 4u);
    put32le(ph + 24, 1u);
    put32le(ph + 28, 4u);
    return 200u;
}

static size_t build_fuzz_classifier_iso(uint8_t *buf, size_t cap,
                                         const uint8_t *elf, size_t elf_size) {
    const size_t sector_size = 2048u;
    const size_t total_bytes = 22u * sector_size;
    assert(cap >= total_bytes && elf_size > 0 && elf_size <= sector_size);
    memset(buf, 0, total_bytes);

    uint8_t *pvd = buf + 16u * sector_size;
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    memset(pvd + 40, ' ', 32);
    memcpy(pvd + 40, "FUZZ_CLASSIFIER_VOLUME", 20);
    pvd[158] = 17;
    pvd[162] = 0;
    pvd[166] = 0;
    pvd[167] = 8;
    pvd[170] = 0;
    pvd[172] = 8;
    const uint8_t dot = 0;
    append_iso_record(pvd + 156, &dot, 1, 17, 2048, true);

    uint8_t *root = buf + 17u * sector_size;
    const uint8_t dotdot = 1;
    size_t off = 0;
    off += append_iso_record(root + off, &dot, 1, 17, 2048, true);
    off += append_iso_record(root + off, &dotdot, 1, 17, 2048, true);
    off += append_iso_record(root + off, "PSP_GAME", 8, 18, 2048, true);

    uint8_t *game = buf + 18u * sector_size;
    off = 0;
    off += append_iso_record(game + off, &dot, 1, 18, 2048, true);
    off += append_iso_record(game + off, &dotdot, 1, 17, 2048, true);
    off += append_iso_record(game + off, "SYSDIR", 6, 19, 2048, true);

    uint8_t *sysdir = buf + 19u * sector_size;
    off = 0;
    off += append_iso_record(sysdir + off, &dot, 1, 19, 2048, true);
    off += append_iso_record(sysdir + off, &dotdot, 1, 18, 2048, true);
    off += append_iso_record(sysdir + off, "EBOOT.BIN", 9, 20, (uint32_t)elf_size, false);
    off += append_iso_record(sysdir + off, "BOOT.BIN", 8, 21, (uint32_t)elf_size, false);
    memcpy(buf + 20u * sector_size, elf, elf_size);
    memcpy(buf + 21u * sector_size, elf, elf_size);
    return total_bytes;
}

static void test_fuzz_elf_classifier(unsigned iters) {
    printf("[FUZZ] Testing ELF32/MIPS executable classifier (%u iterations)...\n", iters);
    fflush(stdout);

    uint8_t elf_seed[256];
    size_t elf_size = build_fuzz_elf(elf_seed, sizeof(elf_seed));
    size_t iso_size = 22u * 2048u;
    uint8_t *iso_seed = (uint8_t *)malloc(iso_size);
    uint8_t *iso_mutated = (uint8_t *)malloc(iso_size);
    uint8_t elf_mutated[512];
    assert(iso_seed && iso_mutated);

    build_fuzz_classifier_iso(iso_seed, iso_size, elf_seed, elf_size);
    const char *iso_path = SR_SELFTEST_BUILD_ROOT "/fuzz_classifier_temp.iso";
    write_file_bytes(iso_path, iso_seed, iso_size);
    NkIsoExecutableReport report;
    assert(nk_iso_classify_executables(iso_path, &report) == NK_OK);
    assert(report.selected == NK_ISO_EXEC_SELECTION_EBOOT);
    assert(report.eboot.kind == NK_ISO_EXEC_MIPS_ELF32);

    unsigned selected = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(elf_mutated, elf_seed, elf_size);
        size_t cur_size = elf_size;
        mutate_elf_field(elf_mutated, cur_size);
        mutate_buffer(elf_mutated, &cur_size, sizeof(elf_mutated));
        memcpy(iso_mutated, iso_seed, iso_size);
        uint32_t extent_size = cur_size < 2048u ? (uint32_t)cur_size : 2048u;
        memcpy(iso_mutated + 20u * 2048u, elf_mutated, extent_size);
        uint8_t *eboot_size = iso_mutated + 19u * 2048u + 68u + 10u;
        put32_iso_both(eboot_size, extent_size);
        write_file_bytes(iso_path, iso_mutated, iso_size);

        assert(nk_iso_classify_executables(iso_path, &report) == NK_OK);
        if (report.selected == NK_ISO_EXEC_SELECTION_EBOOT) {
            assert(report.eboot.kind == NK_ISO_EXEC_MIPS_ELF32 && !report.boot_fallback);
            assert(strcmp(report.selected_path, "EBOOT.BIN") == 0);
            selected++;
        } else if (report.selected == NK_ISO_EXEC_SELECTION_BOOT) {
            assert(report.eboot.kind == NK_ISO_EXEC_PSP_ENCRYPTED ||
                   report.eboot.kind == NK_ISO_EXEC_EMPTY_OR_ZERO);
            assert(report.boot.kind == NK_ISO_EXEC_MIPS_ELF32 && report.boot_fallback);
            assert(strcmp(report.selected_path, "BOOT.BIN") == 0);
            selected++;
        } else {
            assert(report.selected == NK_ISO_EXEC_SELECTION_NONE);
        }
    }

    remove(iso_path);
    free(iso_seed);
    free(iso_mutated);
    printf("[FUZZ] ELF classifier completed: %u/%u selected, 0 crashes\n", selected, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 3. XB Archive Seed Builder & Harness
 * -------------------------------------------------------------------------- */
typedef struct {
    uint8_t *data;
    size_t size;
    size_t cap;
} FuzzByteBuffer;

static void bb_reserve(FuzzByteBuffer *b, size_t extra) {
    if (b->size + extra <= b->cap) return;
    size_t new_cap = b->cap ? b->cap * 2 : 128;
    while (new_cap < b->size + extra) new_cap *= 2;
    b->data = (uint8_t *)realloc(b->data, new_cap);
    assert(b->data);
    b->cap = new_cap;
}

static void bb_append(FuzzByteBuffer *b, const void *p, size_t n) {
    bb_reserve(b, n);
    if (n) memcpy(b->data + b->size, p, n);
    b->size += n;
}

static void bb_u32(FuzzByteBuffer *b, uint32_t v, bool be) {
    uint8_t bytes[4] = {
        (uint8_t)(be ? v >> 24 : v),
        (uint8_t)(be ? v >> 16 : v >> 8),
        (uint8_t)(be ? v >> 8 : v >> 16),
        (uint8_t)(be ? v : v >> 24)
    };
    bb_append(b, bytes, 4);
}

static void bb_pad4(FuzzByteBuffer *b) {
    static const uint8_t zeros[4] = { 0 };
    size_t pad = (4u - (b->size & 3u)) & 3u;
    bb_append(b, zeros, pad);
}

static uint8_t sjis_hash_byte(const uint8_t *p, size_t n) {
    uint8_t v = 0;
    for (size_t i = 0; i < n; i++) {
        v = (uint8_t)((((v & 0x7fu) << 1) | ((v & 0x80u) >> 7)) ^ p[i]);
    }
    return v;
}

static FuzzByteBuffer make_xb_archive(const char *rel_path, const uint8_t *payload,
                                      size_t payload_len, NkXbCompression comp,
                                      bool be) {
    FuzzByteBuffer names = { 0 };
    size_t path_len = strlen(rel_path);
    uint8_t len_byte = (uint8_t)path_len;
    uint8_t hash_byte = sjis_hash_byte((const uint8_t *)rel_path, path_len);
    bb_append(&names, &len_byte, 1);
    bb_append(&names, &hash_byte, 1);
    bb_append(&names, rel_path, path_len);
    uint8_t zero = 0;
    bb_append(&names, &zero, 1);

    FuzzByteBuffer string_sec = { 0 };
    bb_u32(&string_sec, (uint32_t)names.size, be);
    bb_u32(&string_sec, 0, be);
    bb_append(&string_sec, names.data, names.size);
    bb_pad4(&string_sec);
    free(names.data);

    FuzzByteBuffer body = { 0 };
    if (comp == NK_XB_COMPRESSION_NONE) {
        bb_append(&body, payload, payload_len);
        bb_pad4(&body);
    } else {
        /* Prefix 8-byte header: expanded_size, compressed_size */
        bb_u32(&body, (uint32_t)payload_len, be);
        bb_u32(&body, (uint32_t)payload_len, be);
        bb_append(&body, payload, payload_len);
        bb_pad4(&body);
    }

    size_t data_start = 8 + 1 * 8 + string_sec.size;
    assert((data_start & 3u) == 0);
    uint32_t packed = ((uint32_t)comp << 28) | (uint32_t)(data_start / 4);

    FuzzByteBuffer fst = { 0 };
    bb_u32(&fst, (uint32_t)payload_len, be);
    bb_u32(&fst, packed, be);

    FuzzByteBuffer out = { 0 };
    static const uint8_t sig[4] = { 0x78, 0x65, 0x00, 0x01 };
    bb_append(&out, sig, 4);
    bb_u32(&out, 1, be); /* entry count */
    bb_append(&out, fst.data, fst.size);
    bb_append(&out, string_sec.data, string_sec.size);
    bb_append(&out, body.data, body.size);

    free(fst.data);
    free(string_sec.data);
    free(body.data);
    return out;
}

static void test_fuzz_xb(unsigned iters) {
    printf("[FUZZ] Testing XB archive in-memory parser (%u iterations)...\n", iters);
    fflush(stdout);

    static const uint8_t item_data[] = "synthetic fuzz archive entry payload";
    FuzzByteBuffer seed = make_xb_archive("data/fuzz.bin", item_data,
                                          sizeof(item_data) - 1,
                                          NK_XB_COMPRESSION_NONE, false);

    /* Verify clean open */
    NkXbArchive base_arch;
    char err[256];
    assert(nk_xb_open_memory(seed.data, seed.size, "seed.xb", false, NULL,
                             &base_arch, err, sizeof(err)) == NK_OK);
    assert(base_arch.entry_count == 1);
    uint8_t out[128];
    size_t out_sz = 0;
    assert(nk_xb_read_entry(&base_arch, 0, out, sizeof(out), &out_sz, err, sizeof(err)) == NK_OK);
    assert(out_sz == sizeof(item_data) - 1);
    nk_xb_close(&base_arch);

    uint8_t mutated[2048];
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        assert(seed.size <= sizeof(mutated));
        memcpy(mutated, seed.data, seed.size);
        size_t cur_size = seed.size;
        mutate_buffer(mutated, &cur_size, sizeof(mutated));

        bool be = (i & 1) != 0;
        NkXbArchive archive;
        uint8_t *exact = fuzz_exact_copy(mutated, cur_size);
        if (nk_xb_open_memory(exact, cur_size, "mutated.xb", be, NULL,
                              &archive, err, sizeof(err)) == NK_OK) {
            accepted++;
            for (size_t e = 0; e < archive.entry_count; e++) {
                uint8_t buf[256];
                size_t sz = 0;
                (void)nk_xb_read_entry(&archive, e, buf, sizeof(buf), &sz, err, sizeof(err));
            }
            nk_xb_close(&archive);
        }
        free(exact);
    }

    free(seed.data);
    printf("[FUZZ] XB archive completed: %u/%u accepted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 4. PRX Loader / ELF / ~PSP Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static size_t build_fuzz_prx(uint8_t *buf, size_t cap) {
    assert(cap >= 512);
    memset(buf, 0, cap);

    /* ELF Header (52 bytes) */
    buf[0] = 0x7F; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 1; /* ELF32 */
    buf[5] = 1; /* LE */
    buf[6] = 1; /* EV_CURRENT */
    /* e_type = ET_PSP (0xFFA0) */
    buf[16] = 0xA0; buf[17] = 0xFF;
    /* e_machine = EM_MIPS (8) */
    buf[18] = 8; buf[19] = 0;
    /* e_version = 1 */
    buf[20] = 1;
    /* e_entry = 0x08804000 */
    buf[24] = 0x00; buf[25] = 0x40; buf[26] = 0x80; buf[27] = 0x08;
    /* e_phoff = 52 */
    buf[28] = 52;
    /* e_ehsize = 52 */
    buf[40] = 52;
    /* e_phentsize = 32 */
    buf[42] = 32;
    /* e_phnum = 2 (PT_LOAD, PT_REL_A) */
    buf[44] = 2;

    /* Program Header 0: PT_LOAD at offset 52 */
    uint32_t seg_file_off = 52u + 64u; /* 116 */
    uint32_t seg_vaddr = 0;
    uint32_t modinfo_file_off = seg_file_off + 16u; /* p_paddr points here */
    uint32_t seg_filesz = 128;
    uint32_t seg_memsz = 128;

    uint8_t *ph0 = buf + 52;
    ph0[0] = 1; /* PT_LOAD */
    ph0[4] = (uint8_t)seg_file_off;
    ph0[8] = (uint8_t)seg_vaddr;
    ph0[12] = (uint8_t)modinfo_file_off; /* p_paddr */
    ph0[16] = (uint8_t)seg_filesz;
    ph0[20] = (uint8_t)seg_memsz;
    ph0[24] = 7; /* PF_R | PF_W | PF_X */
    ph0[28] = 4; /* p_align */

    /* Program Header 1: PT_REL_A at offset 84 */
    uint32_t rel_file_off = seg_file_off + seg_filesz; /* 244 */
    uint32_t rel_filesz = 16; /* 2 reloc records */

    uint8_t *ph1 = buf + 84;
    ph1[0] = 0xA0; ph1[1] = 0x00; ph1[2] = 0x00; ph1[3] = 0x70; /* PT_REL_A */
    ph1[4] = (uint8_t)rel_file_off;
    ph1[16] = (uint8_t)rel_filesz;
    ph1[20] = (uint8_t)rel_filesz;

    /* SceModuleInfo at modinfo_file_off (52 bytes) */
    uint8_t *modinfo = buf + modinfo_file_off;
    modinfo[2] = 1; modinfo[3] = 0; /* version 1.0 */
    memcpy(modinfo + 4, "fuzz_module", 12);
    /* exp_start = 0, exp_end = 0, imp_start = 0, imp_end = 0 */

    /* Relocation stream at rel_file_off: HI16 (kind 5) + LO16 (kind 6) */
    uint8_t *rel = buf + rel_file_off;
    /* Record 0: HI16 at offset 0 of seg 0 targeting seg 0 */
    rel[0] = 0; /* offset */
    rel[4] = 5; /* kind 5 */
    /* Record 1: LO16 at offset 4 of seg 0 targeting seg 0 */
    rel[8] = 4;
    rel[12] = 6; /* kind 6 */

    return rel_file_off + rel_filesz;
}

static size_t build_fuzz_prx_b(uint8_t *buf, size_t cap) {
    assert(cap >= 512);
    memset(buf, 0, cap);
    memcpy(buf, "\x7F" "ELF", 4);
    buf[4] = 1;
    buf[5] = 1;
    buf[6] = 1;
    put16le(buf + 16, 0xFFA0u);
    put16le(buf + 18, 8u);
    put32le(buf + 20, 1u);
    put32le(buf + 24, 52u);
    put32le(buf + 28, 52u);
    put16le(buf + 40, 52u);
    put16le(buf + 42, 32u);
    put16le(buf + 44, 2u);

    uint32_t seg_off = 116u;
    uint8_t *ph0 = buf + 52;
    put32le(ph0 + 0, 1u);
    put32le(ph0 + 4, seg_off);
    put32le(ph0 + 8, 0x1000u);
    put32le(ph0 + 12, seg_off);
    put32le(ph0 + 16, 64u);
    put32le(ph0 + 20, 64u);
    put32le(ph0 + 24, 7u);
    put32le(ph0 + 28, 4u);

    uint32_t rel_off = seg_off + 64u;
    uint32_t rel_size = 17u;
    uint8_t *ph1 = buf + 84;
    put32le(ph1 + 0, 0x700000A1u);
    put32le(ph1 + 4, rel_off);
    put32le(ph1 + 16, rel_size);
    put32le(ph1 + 20, rel_size);

    uint8_t *modinfo = buf + seg_off;
    modinfo[2] = 1;
    memcpy(modinfo + 4, "fuzz_b_mod", 10);
    put32le(buf + seg_off + 52u, 0x12345678u);

    uint8_t *rel = buf + rel_off;
    static const uint8_t header[] = {0, 0, 3, 2, 3, 4, 1, 2, 2};
    memcpy(rel, header, sizeof(header));
    put16le(rel + sizeof(header), (uint16_t)(1u | (52u << 3)));
    put32le(rel + sizeof(header) + 2u, 52u);
    put16le(rel + sizeof(header) + 6u, (uint16_t)(2u | (1u << 4)));
    return rel_off + rel_size;
}

static size_t build_fuzz_prx_sectioned(uint8_t *buf, size_t cap) {
    assert(cap >= 1024);
    memset(buf, 0, cap);
    memcpy(buf, "\x7F" "ELF", 4);
    buf[4] = 1;
    buf[5] = 1;
    buf[6] = 1;
    put16le(buf + 16, 0xFFA0u);
    put16le(buf + 18, 8u);
    put32le(buf + 20, 1u);
    put32le(buf + 24, 52u);
    put32le(buf + 28, 52u);
    put16le(buf + 40, 52u);
    put16le(buf + 42, 32u);
    put16le(buf + 44, 1u);
    put16le(buf + 46, 40u);
    put16le(buf + 48, 4u);
    put16le(buf + 50, 3u);

    uint32_t seg_off = 116u;
    uint8_t *ph = buf + 52;
    put32le(ph + 0, 1u);
    put32le(ph + 4, seg_off);
    put32le(ph + 8, 0x1000u);
    put32le(ph + 12, seg_off);
    put32le(ph + 16, 60u);
    put32le(ph + 20, 60u);
    put32le(ph + 24, 7u);
    put32le(ph + 28, 4u);

    uint8_t *modinfo = buf + seg_off;
    modinfo[2] = 1;
    memcpy(modinfo + 4, "fuzz_sectioned", 15);
    put32le(buf + seg_off + 52u, 0x11111111u);
    put32le(buf + seg_off + 56u, 0x22222222u);

    uint32_t rel_off = seg_off + 60u;
    uint8_t *rel = buf + rel_off;
    put32le(rel + 0, 52u);
    put32le(rel + 4, 5u);
    put32le(rel + 8, 56u);
    put32le(rel + 12, 6u);

    uint32_t shstr_off = rel_off + 16u;
    uint8_t *shstr = buf + shstr_off;
    uint32_t info_name = 1u;
    uint32_t reloc_name = info_name + 22u;
    uint32_t shstr_name = reloc_name + 7u;
    memcpy(shstr + info_name, ".rodata.sceModuleInfo", 21);
    memcpy(shstr + reloc_name, ".reloc", 6);
    memcpy(shstr + shstr_name, ".shstrtab", 9);
    uint32_t shstr_size = shstr_name + 10u;

    uint32_t shoff = shstr_off + shstr_size;
    put32le(buf + 32, shoff);
    uint8_t *sh = buf + shoff;
    put32le(sh + 40, 1u);
    put32le(sh + 44, 1u);
    put32le(sh + 52, 0x1000u);
    put32le(sh + 56, seg_off);
    put32le(sh + 60, 52u);
    put32le(sh + 80, reloc_name);
    put32le(sh + 84, 0x700000A0u);
    put32le(sh + 92, 0x1000u);
    put32le(sh + 96, rel_off);
    put32le(sh + 100, 16u);
    put32le(sh + 120, shstr_name);
    put32le(sh + 124, 3u);
    put32le(sh + 136, shstr_off);
    put32le(sh + 140, shstr_size);
    return shoff + 4u * 40u;
}

static void mutate_elf_field(uint8_t *data, size_t size) {
    static const size_t offsets[] = {
        16, 18, 20, 24, 28, 32, 40, 42, 44, 46, 48, 50,
        52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96
    };
    static const uint32_t values[] = {
        0, 1, 2, 4, 8, 32, 40, 52, 64, 128, 200, 256,
        0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu
    };
    size_t offset = offsets[fuzz_rand32() % (sizeof(offsets) / sizeof(offsets[0]))];
    uint32_t value = values[fuzz_rand32() % (sizeof(values) / sizeof(values[0]))];
    if (offset + 4 <= size) put32le(data + offset, value);
    else if (offset + 2 <= size) put16le(data + offset, (uint16_t)value);
}

static size_t build_fuzz_psp_container(uint8_t *buf, size_t cap) {
    assert(cap >= 128);
    memset(buf, 0, cap);
    memcpy(buf, "~PSP", 4);
    buf[4] = 0x01; buf[5] = 0x00;
    buf[0x27] = 1; /* 1 segment */
    /* BSS size at 0x38 = 0x100 */
    buf[0x38] = 0x00; buf[0x39] = 0x01;
    /* Segment 0 size at 0x54 = 0x1000 */
    buf[0x54] = 0x00; buf[0x55] = 0x10;
    return 128;
}

static void test_fuzz_prx(unsigned iters) {
    printf("[FUZZ] Testing PRX A/B/section walkers and ~PSP container (%u iterations)...\n", iters);
    fflush(stdout);

    uint8_t seed_a[1024], seed_b[1024], seed_section[1024], seed_psp[256];
    size_t size_a = build_fuzz_prx(seed_a, sizeof(seed_a));
    size_t size_b = build_fuzz_prx_b(seed_b, sizeof(seed_b));
    size_t size_section = build_fuzz_prx_sectioned(seed_section, sizeof(seed_section));
    size_t size_psp = build_fuzz_psp_container(seed_psp, sizeof(seed_psp));

    SrPrxImage base_img;
    char err[256];
    reset_guest_arena();
    int rc = sr_prx_load_from_memory(seed_a, size_a, 0x08800000u,
                                     &base_img, err, sizeof(err));
    assert(rc == 0 && strcmp(base_img.modname, "fuzz_module") == 0);
    sr_prx_image_free(&base_img);

    reset_guest_arena();
    rc = sr_prx_load_from_memory(seed_b, size_b, 0x08800000u,
                                 &base_img, err, sizeof(err));
    assert(rc == 0 && strcmp(base_img.modname, "fuzz_b_mod") == 0);
    assert(get32le(s_guest_arena + 0x1000u + 52u) == 0x12345678u + 0x08801000u);
    sr_prx_image_free(&base_img);

    reset_guest_arena();
    rc = sr_prx_load_from_memory(seed_section, size_section, 0x08800000u,
                                 &base_img, err, sizeof(err));
    if (rc != 0 || strcmp(base_img.modname, "fuzz_sectioned") != 0) {
        fprintf(stderr, "sectioned PRX seed failed: %s\n", err);
    }
    assert(rc == 0 && strcmp(base_img.modname, "fuzz_sectioned") == 0);
    sr_prx_image_free(&base_img);

    reset_guest_arena();
    rc = sr_prx_load_from_memory(seed_psp, size_psp, 0x08800000u,
                                 &base_img, err, sizeof(err));
    assert(rc != 0 && strstr(err, "~PSP") != NULL);
    sr_prx_image_free(&base_img);

    uint8_t bomb[1024];
    memcpy(bomb, seed_a, size_a);
    put32le(bomb + 72, UINT32_MAX);
    reset_guest_arena();
    rc = sr_prx_load_from_memory(bomb, size_a, 0x08800000u,
                                 &base_img, err, sizeof(err));
    assert(rc != 0);
    assert(strstr(err, "image exceeds 64 MiB") != NULL);
    assert(guest_arena_is_guard());
    sr_prx_image_free(&base_img);

    uint8_t mutated[2048];
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        const uint8_t *chosen_seed = seed_a;
        size_t chosen_size = size_a;
        switch (i % 4u) {
            case 1:
                chosen_seed = seed_b;
                chosen_size = size_b;
                break;
            case 2:
                chosen_seed = seed_section;
                chosen_size = size_section;
                break;
            default:
                if (i % 4u != 3u) {
                    chosen_seed = seed_a;
                    chosen_size = size_a;
                } else {
                    chosen_seed = seed_psp;
                    chosen_size = size_psp;
                }
                break;
        }

        memcpy(mutated, chosen_seed, chosen_size);
        size_t cur_size = chosen_size;
        mutate_elf_field(mutated, cur_size);
        mutate_buffer(mutated, &cur_size, sizeof(mutated));

        SrPrxImage img;
        reset_guest_arena();
        uint8_t *exact = fuzz_exact_copy(mutated, cur_size);
        rc = sr_prx_load_from_memory(exact, cur_size, 0x08800000u,
                                     &img, err, sizeof(err));
        if (rc == 0) {
            assert(guest_arena_writes_within_segments(&img));
            accepted++;
        } else if (strstr(err, "guest write failed") == NULL) {
            assert(guest_arena_is_guard());
        }
        sr_prx_image_free(&img);
        free(exact);
    }

    printf("[FUZZ] PRX / ~PSP loader completed: %u/%u accepted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 5. Title Manifest JSON Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static const char s_valid_manifest_json[] =
    "{\n"
    "  \"schema_version\": 1,\n"
    "  \"id\": \"fuzz-test-title\",\n"
    "  \"display_name\": \"Fuzz Test Title\",\n"
    "  \"kind\": \"synthetic\",\n"
    "  \"executable\": {\"base\": 0, \"entry\": 142606336, \"bss_metadata_source\": \"elf\", \"extra_executable_spans\": []},\n"
    "  \"modules\": [{\"name\": \"main.prx\", \"load_address\": 146800640, \"required\": true, \"role\": \"guest-prx\"}],\n"
    "  \"filesystem\": {\"data_root\": \"data\", \"memory_stick_root\": \"ms\", \"device_prefixes\": [\"host0:\"]},\n"
    "  \"hle_profile\": \"standard\",\n"
    "  \"feature_requirements\": [\"allegrex\"],\n"
    "  \"verification_profile\": \"smoke\"\n"
    "}";

static void test_fuzz_manifest(unsigned iters) {
    printf("[FUZZ] Testing Title Manifest JSON parser (%u iterations)...\n", iters);
    fflush(stdout);

    size_t seed_size = strlen(s_valid_manifest_json);
    NkTitleEntry base_entry;
    char err[256];
    assert(nk_title_manifest_parse_buffer(s_valid_manifest_json, seed_size,
                                          true, &base_entry, err, sizeof(err)));
    assert(strcmp(base_entry.id, "fuzz-test-title") == 0);

    uint8_t mutated[4096];
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(mutated, s_valid_manifest_json, seed_size);
        size_t cur_size = seed_size;
        mutate_buffer(mutated, &cur_size, sizeof(mutated));

        NkTitleEntry entry;
        uint8_t *exact = fuzz_exact_copy(mutated, cur_size);
        if (nk_title_manifest_parse_buffer((const char *)exact, cur_size,
                                           true, &entry, err, sizeof(err))) {
            accepted++;
        }
        free(exact);
    }

    printf("[FUZZ] Title Manifest JSON completed: %u/%u accepted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 6. Per-Game Input Profile JSON Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static const char s_valid_input_profile_json[] =
    "{\n"
    "  \"schema_version\": 2,\n"
    "  \"device\": { \"guid\": \"030000005e0400008e02000000007200\","
    " \"name_hint\": \"Test Pad\" },\n"
    "  \"calibration\": {\n"
    "    \"trigger_threshold\": 8192,\n"
    "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
    "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
    "  },\n"
    "  \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
    "  \"navigation_bindings\": [ { \"action\": \"confirm\", \"primary\": \"button:south\" } ],\n"
    "  \"per_title\": [\n"
    "    { \"disc_id\": \"TEST00001\", \"profile\": {\n"
    "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
    "        \"calibration\": {\n"
    "          \"trigger_threshold\": 8192,\n"
    "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
    "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
    "        },\n"
    "        \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
    "        \"navigation_bindings\": [] } }\n"
    "  ]\n"
    "}";

/* A document that loaded is a document the runtime has to be able to use
 * unchanged, so a mutated input that is accepted must satisfy what a
 * hand-written one does: every mapping validates, every stored disc ID is one
 * the per-title whitelist accepts, and the table is within its bound. */
static void assert_loaded_profile_is_usable(const NkInputProfileFile *doc) {
    char why[256];
    assert(nk_input_profile_validate(&doc->global, why, sizeof(why)) == NK_OK);
    assert(doc->title_count >= 0 && doc->title_count <= NK_INPUT_MAX_PER_TITLE);
    for (int i = 0; i < doc->title_count; i++) {
        assert(nk_input_profile_disc_id_safe(doc->title_disc_id[i]));
        assert(nk_input_profile_validate(&doc->title[i], why, sizeof(why)) == NK_OK);
        assert(nk_input_profile_file_find_title(doc, doc->title_disc_id[i]) == i);
    }
}

static void test_fuzz_input_profile(unsigned iters) {
    printf("[FUZZ] Testing per-game input profile parser (%u iterations)...\n", iters);
    fflush(stdout);

    const char *profile_path = SR_SELFTEST_BUILD_ROOT "/fuzz_input_profile_temp.json";
    size_t seed_size = strlen(s_valid_input_profile_json);
    size_t cap = seed_size * 2u + 64u;
    char err[256];
    NkInputProfileFile base;
    uint8_t *mutated = (uint8_t *)malloc(cap);
    assert(mutated != NULL);

    err[0] = '\0';
    assert(nk_input_profile_file_parse_json(&base, s_valid_input_profile_json, seed_size,
                                            err, sizeof(err)) == NK_OK);
    assert(base.title_count == 1);
    assert_loaded_profile_is_usable(&base);

    unsigned accepted = 0;
    unsigned accepted_from_file = 0;
    for (unsigned i = 0; i < iters; i++) {
        NkInputProfileFile doc;
        size_t cur_size = seed_size;

        memcpy(mutated, s_valid_input_profile_json, seed_size);
        mutate_buffer(mutated, &cur_size, cap);

        err[0] = '\0';
        if (nk_input_profile_file_parse_json(&doc, (const char *)mutated, cur_size,
                                             err, sizeof(err)) == NK_OK) {
            accepted++;
            assert_loaded_profile_is_usable(&doc);
        }

        /* Every 16th input also crosses the file boundary, so the loader's
         * size cap and read path are fuzzed and not only the parser's. */
        if ((i % 16u) == 0u) {
            write_file_bytes(profile_path, mutated, cur_size);
            if (nk_input_profile_file_load(&doc, profile_path, err, sizeof(err)) == NK_OK) {
                accepted_from_file++;
                assert_loaded_profile_is_usable(&doc);
            }
        }
    }

    remove(profile_path);
    free(mutated);

    printf("[FUZZ] Input profile parser completed: %u/%u accepted, %u via the file loader, 0 crashes\n",
           accepted, iters, accepted_from_file);
    fflush(stdout);
}

/* The digests come from the one SHA-256 the player and the runtime share (nk_sha256_* in
   src/core/nk_shared_helpers.h, checked against known answers in
   tests/native/test_shared_helpers.c and tests/native/vfpu_tables_selftest.c). */
static void fuzz_sha_finish(NkSha256 *ctx, char out[65]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    nk_sha256_finish(ctx, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

static void fuzz_sha_file(const char *path, char out[65]) {
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    uint8_t buffer[4096];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        nk_sha256_update(&ctx, buffer, count);
    }
    assert(!ferror(file));
    assert(fclose(file) == 0);
    fuzz_sha_finish(&ctx, out);
}

/* JSON-aware mutation for the package stage (#969). Byte mutation of these documents
 * almost never survives the parser and the completion manifest's artifact digests, so
 * the stage edits the parsed shape instead: it replaces, removes, duplicates or swaps
 * a member or value, or inserts whitespace, on a document that stays well formed, and
 * then re-records the artifact digests, so each input reaches the field checks. */
#define FUZZ_JSON_MAX_SPANS 512u

typedef struct {
    size_t start;        /* first byte of the value */
    size_t end;          /* one past its last byte */
    size_t member_start; /* the key's opening quote, or SIZE_MAX outside an object */
} FuzzJsonSpan;

typedef struct {
    const char *text;
    size_t size;
    size_t pos;
    FuzzJsonSpan spans[FUZZ_JSON_MAX_SPANS];
    size_t count;
} FuzzJsonScan;

static void fuzz_json_ws(FuzzJsonScan *s) {
    while (s->pos < s->size && (s->text[s->pos] == ' ' || s->text[s->pos] == '\t' ||
                                s->text[s->pos] == '\r' || s->text[s->pos] == '\n')) {
        s->pos++;
    }
}

static bool fuzz_json_string(FuzzJsonScan *s) {
    if (s->pos >= s->size || s->text[s->pos] != '"') return false;
    s->pos++;
    while (s->pos < s->size && s->text[s->pos] != '"') {
        if (s->text[s->pos] == '\\') s->pos++;
        s->pos++;
    }
    if (s->pos >= s->size) return false;
    s->pos++;
    return true;
}

static bool fuzz_json_value(FuzzJsonScan *s, size_t member_start, unsigned depth) {
    fuzz_json_ws(s);
    if (s->pos >= s->size || depth > 32u) return false;
    size_t start = s->pos;
    char c = s->text[s->pos];
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        s->pos++;
        fuzz_json_ws(s);
        if (s->pos < s->size && s->text[s->pos] == close) {
            s->pos++;
        } else {
            for (;;) {
                size_t key = SIZE_MAX;
                if (c == '{') {
                    fuzz_json_ws(s);
                    key = s->pos;
                    if (!fuzz_json_string(s)) return false;
                    fuzz_json_ws(s);
                    if (s->pos >= s->size || s->text[s->pos] != ':') return false;
                    s->pos++;
                }
                if (!fuzz_json_value(s, key, depth + 1u)) return false;
                fuzz_json_ws(s);
                if (s->pos >= s->size) return false;
                if (s->text[s->pos] == ',') { s->pos++; continue; }
                if (s->text[s->pos] == close) { s->pos++; break; }
                return false;
            }
        }
    } else if (c == '"') {
        if (!fuzz_json_string(s)) return false;
    } else {
        while (s->pos < s->size && strchr(",]} \t\r\n", s->text[s->pos]) == NULL &&
               s->text[s->pos] != '\0') {
            s->pos++;
        }
        if (s->pos == start) return false;
    }
    if (s->count < FUZZ_JSON_MAX_SPANS) {
        FuzzJsonSpan *span = &s->spans[s->count++];
        span->start = start;
        span->end = s->pos;
        span->member_start = member_start;
    }
    return true;
}

/* Replace text[at, at + removed) with insert; false when the result would not fit. */
static bool fuzz_json_splice(char *text, size_t *size, size_t cap, size_t at, size_t removed,
                             const char *insert, size_t inserted) {
    if (at > *size || removed > *size - at || *size - removed > cap - inserted) return false;
    memmove(text + at + inserted, text + at + removed, *size - at - removed);
    memcpy(text + at, insert, inserted);
    *size = *size - removed + inserted;
    return true;
}

static void mutate_fuzz_json(char *text, size_t *size, size_t cap) {
    static FuzzJsonScan scan;
    static const char *const values[] = {
        "null", "true", "false", "0", "-1", "1", "2", "3", "4294967296", "1e999", "-0",
        "0.5", "\"\"", "\"..\"", "\"../package.json\"", "\"/absolute\"", "\"C:\\\\x\"",
        "\"0x00000000\"", "\"0xFFFFFFFF\"", "\"0x1\"", "\"\\u0000\"", "\"\\ud800\"",
        "\"a/b\"", "\"a\\\\b\"", "{}", "[]", "[{}]", "[null]", "{\"\":0}",
        "\"0000000000000000000000000000000000000000000000000000000000000000\"",
        "\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"",
        "\"synthetic-allegrex-v1\"", "\"EBOOT.BIN\"", "\"build-report.json\""
    };
    if (fuzz_rand32() % 8u == 0u) {
        mutate_buffer((uint8_t *)text, size, cap);
        return;
    }
    memset(&scan, 0, sizeof(scan));
    scan.text = text;
    scan.size = *size;
    if (!fuzz_json_value(&scan, SIZE_MAX, 0u) || scan.count == 0u) {
        mutate_buffer((uint8_t *)text, size, cap);
        return;
    }
    /* The last span recorded is the root; mutate below it. */
    size_t inner = scan.count > 1u ? scan.count - 1u : scan.count;
    const FuzzJsonSpan span = scan.spans[fuzz_rand32() % inner];
    char copy[1024];
    switch (fuzz_rand32() % 6u) {
    case 0: { /* replace a value */
        const char *value = values[fuzz_rand32() % (sizeof(values) / sizeof(values[0]))];
        (void)fuzz_json_splice(text, size, cap, span.start, span.end - span.start,
                               value, strlen(value));
        break;
    }
    case 1: { /* remove a member, with the comma that separated it */
        if (span.member_start == SIZE_MAX) break;
        size_t from = span.member_start, to = span.end;
        size_t after = to;
        while (after < *size && strchr(" \t\r\n", text[after]) && text[after]) after++;
        if (after < *size && text[after] == ',') {
            to = after + 1u;
        } else {
            size_t before = from;
            while (before > 0u && strchr(" \t\r\n", text[before - 1u]) && text[before - 1u]) before--;
            if (before > 0u && text[before - 1u] == ',') from = before - 1u;
        }
        (void)fuzz_json_splice(text, size, cap, from, to - from, "", 0u);
        break;
    }
    case 2: { /* duplicate a member (the later copy is the one a last-wins parser keeps) */
        if (span.member_start == SIZE_MAX) break;
        size_t length = span.end - span.member_start;
        if (length + 1u > sizeof(copy)) break;
        memcpy(copy, text + span.member_start, length);
        copy[length] = ',';
        (void)fuzz_json_splice(text, size, cap, span.member_start, 0u, copy, length + 1u);
        break;
    }
    case 3: { /* put another value of the document in this one's place */
        const FuzzJsonSpan other = scan.spans[fuzz_rand32() % inner];
        size_t length = other.end - other.start;
        if (length > sizeof(copy)) break;
        memcpy(copy, text + other.start, length);
        (void)fuzz_json_splice(text, size, cap, span.start, span.end - span.start, copy, length);
        break;
    }
    case 4: { /* whitespace before a value: the document means the same */
        static const char *const spaces[] = { " ", "\n", "\t", "  \r\n" };
        const char *ws = spaces[fuzz_rand32() % 4u];
        (void)fuzz_json_splice(text, size, cap, span.start, 0u, ws, strlen(ws));
        break;
    }
    default: { /* change one character inside a string or number value */
        if (span.end - span.start < 3u) break;
        size_t at = span.start + 1u + fuzz_rand32() % (span.end - span.start - 2u);
        static const char swaps[] = "0129afAF./\\-_ x";
        text[at] = swaps[fuzz_rand32() % (sizeof(swaps) - 1u)];
        break;
    }
    }
}

/* Distinct refusal reasons seen, to show how far into validation the inputs reach. */
#define FUZZ_REASON_SLOTS 256u
typedef struct {
    char reasons[FUZZ_REASON_SLOTS][72];
    unsigned count;
} FuzzReasonSet;

static void fuzz_reason_note(FuzzReasonSet *set, const char *reason) {
    char key[72];
    snprintf(key, sizeof(key), "%s", reason);
    for (unsigned i = 0; i < set->count; i++) {
        if (strcmp(set->reasons[i], key) == 0) return;
    }
    if (set->count < FUZZ_REASON_SLOTS) snprintf(set->reasons[set->count++], 72, "%s", key);
}

/* The completion manifest for the package and report on disk now, with their digests. */
static int fuzz_package_completion(char *out, size_t cap, const char *package_path,
                                   const char *report_path, const char *cache_key_json,
                                   const char *identity_json, const char *executable_name,
                                   const char *fixture_sha) {
    char package_hash[65], report_hash[65];
    fuzz_sha_file(package_path, package_hash);
    fuzz_sha_file(report_path, report_hash);
    int length = snprintf(out, cap,
        "{\"format\":\"nakagawa-aot-cache-completion\",\"schema_version\":2,"
        "\"status\":\"complete\",\"cache_key\":%s,\"title_input_identity\":%s,\"artifacts\":["
        "{\"path\":\"package.json\",\"sha256\":\"%s\"},"
        "{\"path\":\"build-report.json\",\"sha256\":\"%s\"},"
        "{\"path\":\"%s\",\"sha256\":\"%s\"},"
        "{\"path\":\"synthetic-allegrex-v1_image.bin\",\"sha256\":\"%s\"}]}\n",
        cache_key_json, identity_json, package_hash, report_hash, executable_name,
        fixture_sha, fixture_sha);
    assert(length > 0 && (size_t)length < cap);
    return length;
}

/* `over_path_limit`: `root` puts the package's executable past the player's
 * NK_MAX_PATH while the package root itself fits, and the validator must say
 * the paths exceed the player's limit rather than that the executable is
 * missing or escapes its package. */
static void test_fuzz_package_at(const char *root, unsigned iters, bool over_path_limit) {
    static const char fixture_sha[] =
        "f16d05ec6b29248d2c61adb1e9263f78e4f7bace1b955014a2d17872cfe4064d";
    static const char disc_id[] = "TEST00001";
    static const char title_id[] = "synthetic-allegrex-v1";
    static const char executable_name[] = "synthetic-allegrex-v1.exe";
    char package_dir[1024], package_path[1100], report_path[1100];
    char executable_path[1100], image_path[1100], absolute_root[1024];
    char package_json[8192], package_v3_json[8192], report_json[8192];
    char cache_json[4096], cache_key_json[3072];
    char aot_components_json[1024], generated_components_json[1024], native_components_json[512];
    char aot_digest[65], generated_code_digest[65], native_digest[65];
    char completion_json[4096], completion_path[1100];
    char reason[512];

    snprintf(package_dir, sizeof(package_dir), "%s%cpackages%c%s", root,
             nk_platform_path_separator(), nk_platform_path_separator(), disc_id);
    assert(nk_platform_mkdir_p(package_dir));
    snprintf(package_path, sizeof(package_path), "%s%cpackage.json", package_dir,
             nk_platform_path_separator());
    snprintf(report_path, sizeof(report_path), "%s%cbuild-report.json", package_dir,
             nk_platform_path_separator());
    snprintf(executable_path, sizeof(executable_path), "%s%c%s", package_dir,
             nk_platform_path_separator(), executable_name);
    snprintf(image_path, sizeof(image_path), "%s%csynthetic-allegrex-v1_image.bin",
             package_dir, nk_platform_path_separator());
    assert(nk_platform_absolute_path(root, absolute_root, sizeof(absolute_root)));

    static const uint8_t fixture[] = "fixture";
    write_file_bytes(executable_path, fixture, sizeof(fixture) - 1u);
    write_file_bytes(image_path, fixture, sizeof(fixture) - 1u);
    const char *modules_digest =
        "37517e5f3dc66819f61f5a7bb8ace1921282415f10551d2defa5c3eb0985b570";
    const char *codegen_options_digest =
        "ca3d163bab055381827226140568f3bef7eaac187cebd76878e0b63e9e442356";
    const char *identity_digest =
        "b9b7b9d231aafef0cb4254e9d063043d4f74edb82f87d6a828e66ba9b1eb1774";
    static const char identity_json[] =
        "{\"container\":null,"
        "\"disc\":{\"disc_version\":null,\"id\":null,\"region\":null},"
        "\"format\":\"nakagawa-title-input-identity\","
        "\"main_executable\":{\"name\":\"EBOOT.BIN\",\"sha256\":"
        "\"f16d05ec6b29248d2c61adb1e9263f78e4f7bace1b955014a2d17872cfe4064d\"},"
        "\"manifest\":{\"id\":\"synthetic-allegrex-v1\",\"schema_version\":1},"
        "\"modules\":[],\"param_sfo\":null,\"psp_header\":null,\"schema_version\":2,"
        "\"source_media\":null}";
    /* The validator recomputes each key digest as sha256(canonical components + "\n"), so the
     * fixture derives them from the components it writes (the epochs are the native twins). */
    int aot_components_length = snprintf(aot_components_json, sizeof(aot_components_json),
        "{\"analyzer_codegen_epoch\":\"analyzer-codegen-v1\","
        "\"analyzer_sha256\":\"%064d\",\"codegen_options_sha256\":\"%s\","
        "\"codegen_sha256\":\"%064d\",\"executable_sha256\":\"%s\","
        "\"generated_code_abi_epoch\":%d,\"manifest_sha256\":\"%064d\","
        "\"modules_sha256\":\"%s\",\"psp_header_sha256\":null,"
        "\"runtime_abi_epoch\":%d,\"title_input_identity_sha256\":\"%s\"}",
        0, codegen_options_digest, 0, fixture_sha, NK_AOT_GENERATED_CODE_ABI_EPOCH, 0,
        modules_digest, NK_AOT_RUNTIME_ABI_EPOCH, identity_digest);
    assert(aot_components_length > 0 && (size_t)aot_components_length < sizeof(aot_components_json));
    /* generated_code_digest covers the AOT components without runtime_abi_epoch (the generated C
     * can outlive a compatible runtime epoch), hashed the same way as the key digests. */
    int generated_components_length = snprintf(generated_components_json, sizeof(generated_components_json),
        "{\"analyzer_codegen_epoch\":\"analyzer-codegen-v1\","
        "\"analyzer_sha256\":\"%064d\",\"codegen_options_sha256\":\"%s\","
        "\"codegen_sha256\":\"%064d\",\"executable_sha256\":\"%s\","
        "\"generated_code_abi_epoch\":%d,\"manifest_sha256\":\"%064d\","
        "\"modules_sha256\":\"%s\",\"psp_header_sha256\":null,"
        "\"title_input_identity_sha256\":\"%s\"}",
        0, codegen_options_digest, 0, fixture_sha, NK_AOT_GENERATED_CODE_ABI_EPOCH, 0,
        modules_digest, identity_digest);
    assert(generated_components_length > 0 &&
           (size_t)generated_components_length < sizeof(generated_components_json));
    {
        NkSha256 ctx;
        nk_sha256_init(&ctx);
        nk_sha256_update(&ctx, (const uint8_t *)generated_components_json,
                        (size_t)generated_components_length);
        nk_sha256_update(&ctx, (const uint8_t *)"\n", 1u);
        fuzz_sha_finish(&ctx, generated_code_digest);
    }
    int native_components_length = snprintf(native_components_json, sizeof(native_components_json),
        "{\"compile_flags\":\"\",\"compiler_identity\":\"gcc-fixture\","
        "\"compiler_target\":\"fixture-target\",\"generated_code_digest\":\"%s\","
        "\"link_flags\":\"\",\"runtime_abi_epoch\":%d,\"runtime_source_digest\":\"%064d\"}",
        generated_code_digest, NK_AOT_RUNTIME_ABI_EPOCH, 0);
    assert(native_components_length > 0 && (size_t)native_components_length < sizeof(native_components_json));
    {
        NkSha256 ctx;
        nk_sha256_init(&ctx);
        nk_sha256_update(&ctx, (const uint8_t *)aot_components_json, (size_t)aot_components_length);
        nk_sha256_update(&ctx, (const uint8_t *)"\n", 1u);
        fuzz_sha_finish(&ctx, aot_digest);
        nk_sha256_init(&ctx);
        nk_sha256_update(&ctx, (const uint8_t *)native_components_json, (size_t)native_components_length);
        nk_sha256_update(&ctx, (const uint8_t *)"\n", 1u);
        fuzz_sha_finish(&ctx, native_digest);
    }
    int cache_key_length = snprintf(cache_key_json, sizeof(cache_key_json),
        "{\"schema_version\":2,\"aot\":{\"digest\":\"%s\",\"components\":%s},"
        "\"native\":{\"digest\":\"%s\",\"components\":%s}}",
        aot_digest, aot_components_json, native_digest, native_components_json);
    assert(cache_key_length > 0 && (size_t)cache_key_length < sizeof(cache_key_json));
    int cache_length = snprintf(cache_json, sizeof(cache_json),
        "{\"format\":\"nakagawa-aot-cache\",\"schema_version\":2,\"key\":%s,"
        "\"codegen_options\":{},\"runtime_abi_compatibility\":{"
        "\"current_epoch\":%d,\"generated_code_reusable\":true}}",
        cache_key_json, NK_AOT_RUNTIME_ABI_EPOCH);
    assert(cache_length > 0 && (size_t)cache_length < sizeof(cache_json));
    int report_length = snprintf(report_json, sizeof(report_json),
        "{\"format\":\"nakagawa-build-report\",\"schema_version\":1,"
        "\"title_id\":\"%s\",\"runtime_abi\":{\"name\":\"CpuState\",\"version\":2},"
        "\"cache\":%s,"
        "\"input_hashes\":{\"manifest\":{\"sha256\":\"%064d\"},"
        "\"executable\":{\"sha256\":\"%s\"},\"modules\":[],\"psp_header\":null},"
        "\"tools\":{},\"coverage\":{},\"unsupported\":{\"imports\":[],"
        "\"instructions\":[],\"regions\":[]},\"analysis_diagnostics\":[],\"artifacts\":{}}\n",
        title_id, cache_json, 0, fixture_sha);
    assert(report_length > 0 && (size_t)report_length < sizeof(report_json));
    int package_length = snprintf(package_json, sizeof(package_json),
        "{\"format\":\"nakagawa-aot-package\",\"schema_version\":2,\"cache\":%s,"
        "\"title\":{\"id\":\"%s\",\"display_name\":\"Synthetic fixture\","
        "\"kind\":\"retail\",\"manifest_sha256\":\"%064d\","
        "\"protected_digest\":\"%064d\"},"
        "\"inputs\":{\"manifest\":{\"sha256\":\"%064d\"},"
        "\"executable\":{\"sha256\":\"%s\"},\"modules\":[],\"psp_header\":null},"
        "\"title_input_identity\":%s,"
        "\"runtime\":{\"abi\":\"CpuState\",\"abi_version\":2,"
        "\"abi_header_sha256\":\"%064d\",\"run_entry\":\"0x00000000\","
        "\"runtime_contract\":null,\"runtime_bindings\":{},"
        "\"required_runtime_bindings\":[]},"
        "\"executable\":{\"path\":\"%s\",\"sha256\":\"%s\","
        "\"guest_entry\":\"0x00000000\"},\"generated_objects\":[],"
        "\"required_local_assets\":[],\"build_report\":\"build-report.json\"}\n",
        cache_json, title_id, 0, 0, 0, fixture_sha, identity_json, 0,
        executable_name, fixture_sha);
    assert(package_length > 0 && (size_t)package_length < sizeof(package_json));
    write_file_bytes(package_path, package_json, (size_t)package_length);
    write_file_bytes(report_path, report_json, (size_t)report_length);
    snprintf(completion_path, sizeof(completion_path), "%s%ccompletion-manifest.json",
             package_dir, nk_platform_path_separator());
    int completion_length = fuzz_package_completion(
        completion_json, sizeof(completion_json), package_path, report_path, cache_key_json,
        identity_json, executable_name, fixture_sha);
    write_file_bytes(completion_path, completion_json, (size_t)completion_length);

    NkRuntimePackageInfo info;
    NkRuntimePackageStatus initial_status = nk_title_manifest_validate_aot_package(
        absolute_root, disc_id, NULL, title_id, false, "EBOOT.BIN", NULL, NULL, 2,
        &info, reason, sizeof(reason));
    if (over_path_limit) {
        if (initial_status != NK_RUNTIME_PACKAGE_INCOMPATIBLE ||
            strstr(reason, "Package paths exceed the player path limit.") == NULL) {
            fprintf(stderr, "[FUZZ] long-path package (%d): %s\n", (int)initial_status, reason);
        }
        assert(initial_status == NK_RUNTIME_PACKAGE_INCOMPATIBLE);
        assert(strstr(reason, "Package paths exceed the player path limit.") != NULL);
        assert(info.package_root[0] == '\0');
        remove(package_path);
        remove(report_path);
        remove(completion_path);
        remove(executable_path);
        remove(image_path);
        printf("[FUZZ] Package past the player path limit is named as that\n");
        return;
    }
    if (initial_status != NK_RUNTIME_PACKAGE_OK) {
        fprintf(stderr, "[FUZZ] package v2 seed rejected (%d): %s\n",
                (int)initial_status, reason);
    }
    assert(initial_status == NK_RUNTIME_PACKAGE_OK);
    assert(info.package_root[0] != '\0');

    /* Schema v3 keeps the same completion checks while allowing a runtime-only
       package with no generated compiler objects. The legacy v2 seed above must
       remain launchable. */
    const char *schema_marker = "\"schema_version\":2,\"cache\":";
    const char *schema_at = strstr(package_json, schema_marker);
    assert(schema_at != NULL);
    size_t schema_prefix = (size_t)(schema_at - package_json);
    size_t schema_length = strlen("\"schema_version\":2");
    memcpy(package_v3_json, package_json, schema_prefix);
    int v3_suffix = snprintf(package_v3_json + schema_prefix,
                             sizeof(package_v3_json) - schema_prefix,
                             "\"schema_version\":3%s", schema_at + schema_length);
    assert(v3_suffix > 0 &&
           (size_t)v3_suffix < sizeof(package_v3_json) - schema_prefix);
    size_t package_v3_length = schema_prefix + (size_t)v3_suffix;
    write_file_bytes(package_path, package_v3_json, package_v3_length);
    completion_length = fuzz_package_completion(
        completion_json, sizeof(completion_json), package_path, report_path, cache_key_json,
        identity_json, executable_name, fixture_sha);
    write_file_bytes(completion_path, completion_json, (size_t)completion_length);
    NkRuntimePackageStatus v3_status = nk_title_manifest_validate_aot_package(
        absolute_root, disc_id, NULL, title_id, false, "EBOOT.BIN", NULL, NULL, 2,
        &info, reason, sizeof(reason));
    if (v3_status != NK_RUNTIME_PACKAGE_OK) {
        fprintf(stderr, "[FUZZ] package v3 seed rejected (%d): %s\n",
                (int)v3_status, reason);
    }
    assert(v3_status == NK_RUNTIME_PACKAGE_OK);
    printf("[FUZZ] Runtime-only package v3 seed accepted; legacy v2 remains valid\n");

    write_file_bytes(package_path, package_json, (size_t)package_length);
    completion_length = fuzz_package_completion(
        completion_json, sizeof(completion_json), package_path, report_path, cache_key_json,
        identity_json, executable_name, fixture_sha);
    write_file_bytes(completion_path, completion_json, (size_t)completion_length);

    /* Each input changes the package, the build report or the completion manifest; the
     * other two stay valid, and the manifest's artifact digests are re-recorded for the
     * changed file, so an input is judged on its fields. */
    static char mutated[12288];
    static FuzzReasonSet reasons;
    memset(&reasons, 0, sizeof(reasons));
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        unsigned target = i % 8u == 7u ? 2u : (i & 1u);
        write_file_bytes(package_path, package_json, (size_t)package_length);
        write_file_bytes(report_path, report_json, (size_t)report_length);
        if (target < 2u) {
            const char *seed = target == 0u ? package_json : report_json;
            size_t cur_size = target == 0u ? (size_t)package_length : (size_t)report_length;
            memcpy(mutated, seed, cur_size);
            for (unsigned c = fuzz_pick(1u, 2u); c > 0u; c--) {
                mutate_fuzz_json(mutated, &cur_size, sizeof(mutated));
            }
            write_file_bytes(target == 0u ? package_path : report_path, mutated, cur_size);
        }
        completion_length = fuzz_package_completion(
            completion_json, sizeof(completion_json), package_path, report_path, cache_key_json,
            identity_json, executable_name, fixture_sha);
        if (target == 2u) {
            size_t cur_size = (size_t)completion_length;
            memcpy(mutated, completion_json, cur_size);
            mutate_fuzz_json(mutated, &cur_size, sizeof(mutated));
            write_file_bytes(completion_path, mutated, cur_size);
        } else {
            write_file_bytes(completion_path, completion_json, (size_t)completion_length);
        }

        memset(&info, 0xA5, sizeof(info));
        NkRuntimePackageStatus status = nk_title_manifest_validate_aot_package(
            absolute_root, disc_id, NULL, title_id, false, "EBOOT.BIN", NULL, NULL, 2,
            &info, reason, sizeof(reason));
        if (status == NK_RUNTIME_PACKAGE_OK) {
            assert(info.package_root[0] != '\0');
            accepted++;
        } else {
            assert(info.package_root[0] == '\0');
            assert(info.executable_path[0] == '\0');
            assert(info.image_path[0] == '\0');
            fuzz_reason_note(&reasons, reason);
            if (getenv("FUZZ_PACKAGE_REASONS")) {
                fprintf(stderr, "[FUZZ] package refusal: %s\n", reason);
            }
        }
    }

    remove(package_path);
    remove(report_path);
    remove(completion_path);
    remove(executable_path);
    remove(image_path);
    printf("[FUZZ] Package v2 JSON completed: %u/%u accepted, %u distinct refusal reasons, "
           "0 crashes\n", accepted, iters, reasons.count);
    fflush(stdout);
}

static void test_fuzz_package(unsigned iters) {
    test_fuzz_package_at(SR_SELFTEST_BUILD_ROOT "/fuzz_package_root", iters, false);

    /* A user data root long enough that <root>/packages/TEST00001 fits the
       player's NK_MAX_PATH and the executable inside it does not. */
    char long_root[1024];
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT "/fuzz_package_long"));
    assert(nk_platform_absolute_path(SR_SELFTEST_BUILD_ROOT "/fuzz_package_long", long_root,
                                     sizeof(long_root)));
    const size_t root_length = 480u;
    assert(strlen(long_root) + 16u < root_length);
    while (strlen(long_root) < root_length) {
        size_t used = strlen(long_root);
        size_t segment = root_length - used - 1u;
        if (segment > 120u) segment = 120u;
        long_root[used] = nk_platform_path_separator();
        memset(long_root + used + 1u, 'p', segment);
        long_root[used + 1u + segment] = '\0';
    }
    char long_package_dir[1100];
    snprintf(long_package_dir, sizeof(long_package_dir), "%s%cpackages%cTEST00001", long_root,
             nk_platform_path_separator(), nk_platform_path_separator());
    if (nk_platform_path_exceeds_limit(long_package_dir, true)) {
        printf("[FUZZ] Package path-limit case NOT_RUN: this host limits paths to MAX_PATH\n");
        return;
    }
    test_fuzz_package_at(long_root, 0u, true);
}

/* -----------------------------------------------------------------------------
 * 6. Library JSON Seed Builder & Harness
 * -------------------------------------------------------------------------- */
static const char s_valid_library_json[] =
    "{\n"
    "  \"schema_version\": 1,\n"
    "  \"games\": [\n"
    "    {\n"
    "      \"disc_id\": \"TEST00001\",\n"
    "      \"title_name\": \"Fuzz Test Title\",\n"
    "      \"disc_version\": \"1.00\",\n"
    "      \"is_prepared\": true,\n"
    "      \"status\": 1\n"
    "    }\n"
    "  ]\n"
    "}";

static void test_fuzz_library(unsigned iters) {
    printf("[FUZZ] Testing Library JSON parser (%u iterations)...\n", iters);
    fflush(stdout);

    const char *lib_path = SR_SELFTEST_BUILD_ROOT "/fuzz_test_library.json";
    size_t seed_size = strlen(s_valid_library_json);
    write_file_bytes(lib_path, s_valid_library_json, seed_size);

    static NkLibrary base_lib;  /* too large for the stack (NK_MAX_GAMES) */
    assert(nk_library_load(&base_lib, lib_path) == NK_OK);
    assert(nk_library_count(&base_lib) == 1);

    uint8_t mutated[2048];
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(mutated, s_valid_library_json, seed_size);
        size_t cur_size = seed_size;
        mutate_buffer(mutated, &cur_size, sizeof(mutated));

        write_file_bytes(lib_path, mutated, cur_size);

        static NkLibrary lib;  /* too large for the stack (NK_MAX_GAMES) */
        if (nk_library_load(&lib, lib_path) == NK_OK) {
            accepted++;
        }
    }

    remove(lib_path);
    char bak_path[512];
    snprintf(bak_path, sizeof(bak_path), "%s.bak", lib_path);
    remove(bak_path);

    printf("[FUZZ] Library JSON completed: %u/%u accepted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * 7. Built-in PSP decryption boundary fuzz coverage
 *
 * Every parser the decryption boundary exposes to user-supplied bytes gets a
 * seeded mutation harness here: the container probe/framing (~PSP, ~SCE,
 * PBP), the ~PSP header parse, the KeyStore JSON loader, the
 * DEFLATE/zlib/gzip inflater, the KL4E/KL3E decoder and the KIRK command
 * dispatch on attacker-controlled headers.
 *
 * ALL SEEDS ARE SYNTHETIC and built in this file: a tiny source-owned
 * ELF32/MIPS image, a type-2 ~PSP container sealed around it with constant
 * fake keys (never key material), a synthetic KeyStore document, and
 * gzip/zlib/raw-deflate plus KL4E/KL3E streams produced by the small writers
 * below.  No retail, firmware or key bytes are involved.
 *
 * Ceilings asserted by these harnesses (the boundary's own limits):
 *   wrapper depth 8; ~PSP psp_size in [0x150, file size] and segments <= 4;
 *   KeyStore 64 KiB and 512 entries; inflate output <= the cap passed in
 *   (64 MiB in production, 256 KiB here); KL output <= the declared
 *   elf_size; KIRK data_size <= size - header and 16-byte aligned.
 * -------------------------------------------------------------------------- */
#define FUZZ_PSP_TAG 0x5EED3191u /* obviously synthetic; no retail meaning */
#define FUZZ_PSP_CODE 67         /* synthetic KIRK keyvault slot */
#define FUZZ_KEYSTORE_FORMAT "nakagawa-psp-keystore-1"
#define FUZZ_INFLATE_CAP (256u * 1024u)
#define FUZZ_CANARY 0xC7u

/* Constant, obviously-fake key bytes.  Derived from an entry id so each
 * synthetic key differs; this is a test pattern, not key material. */
static void fuzz_fake_key(uint8_t *out, unsigned id) {
    for (unsigned i = 0; i < 16u; i++) {
        out[i] = (uint8_t)(0x11u + 0x23u * (id + i));
    }
}

static void fuzz_hex_encode(const uint8_t *bytes, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2u] = digits[(bytes[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = digits[bytes[i] & 0x0Fu];
    }
    out[n * 2u] = '\0';
}

/* The complete synthetic key set the sealed ~PSP container needs. */
static size_t build_keystore_json(char *buf, size_t cap) {
    uint8_t cmd1[16], vault[16], tag_key[16];
    char cmd1_hex[33], vault_hex[33], tag_hex[33];
    fuzz_fake_key(cmd1, 1u);
    fuzz_fake_key(vault, 2u);
    fuzz_fake_key(tag_key, 3u);
    fuzz_hex_encode(cmd1, sizeof(cmd1), cmd1_hex);
    fuzz_hex_encode(vault, sizeof(vault), vault_hex);
    fuzz_hex_encode(tag_key, sizeof(tag_key), tag_hex);
    int n = snprintf(buf, cap,
                     "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{"
                     "\"kirk.cmd1.key\":\"%s\","
                     "\"kirk.keyvault.%d\":\"%s\","
                     "\"prx.tag.0x%08X\":{\"code\":%d,\"key\":\"%s\"}}}",
                     cmd1_hex, FUZZ_PSP_CODE, vault_hex,
                     (unsigned)FUZZ_PSP_TAG, FUZZ_PSP_CODE, tag_hex);
    assert(n > 0 && (size_t)n < cap);
    return (size_t)n;
}

/* Tiny source-owned ELF32/MIPS image (one PT_LOAD, entry inside it). */
static size_t build_tiny_elf(uint8_t *buf, size_t cap) {
    const uint32_t ehsize = 52u, phsize = 32u, text_off = 84u;
    assert(cap >= 128u);
    memset(buf, 0, cap);
    buf[0] = 0x7Fu; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 1u; buf[5] = 1u; buf[6] = 1u; /* 32-bit, LSB, current */
    put16le(buf + 16, 2u);   /* e_type ET_EXEC */
    put16le(buf + 18, 8u);   /* e_machine EM_MIPS */
    put32le(buf + 20, 1u);   /* e_version */
    put32le(buf + 24, 0x08804000u + text_off); /* e_entry */
    put32le(buf + 28, ehsize);
    put32le(buf + 32, 0u);   /* e_shoff */
    put32le(buf + 36, 0x60000000u);
    put16le(buf + 40, (uint16_t)ehsize);
    put16le(buf + 42, (uint16_t)phsize);
    put16le(buf + 44, 1u);   /* e_phnum */
    put16le(buf + 46, 40u);
    put32le(buf + 52, 1u);   /* p_type PT_LOAD */
    put32le(buf + 56, text_off);
    put32le(buf + 60, 0x08804000u);
    put32le(buf + 64, 0x08804000u);
    put32le(buf + 68, 32u);  /* p_filesz */
    put32le(buf + 72, 0x1000u); /* p_memsz: the entry lies inside */
    put32le(buf + 76, 5u);   /* p_flags RX */
    put32le(buf + 80, 4u);   /* p_align */
    memcpy(buf + text_off, "NK319", 5);
    return (size_t)text_off + 32u;
}

/* ---- gzip / zlib / raw DEFLATE stream writers (harness-local) ---------- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint32_t acc;
    int have;
    int overflow;
} FuzzBits;

static void fuzz_put_bits(FuzzBits *w, uint32_t value, int count) {
    for (int i = 0; i < count; i++) {
        uint32_t bit = (value >> i) & 1u;
        w->acc |= (uint32_t)bit << w->have;
        if (++w->have == 8) {
            if (w->len >= w->cap) { w->overflow = 1; return; }
            w->buf[w->len++] = (uint8_t)w->acc;
            w->acc = 0u;
            w->have = 0;
        }
    }
}

/* DEFLATE packs Huffman codes most-significant bit first. */
static void fuzz_put_code(FuzzBits *w, uint32_t code, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        fuzz_put_bits(w, (code >> i) & 1u, 1);
    }
}

static void fuzz_put_literal(FuzzBits *w, uint8_t byte) {
    if (byte < 144u) fuzz_put_code(w, 0x30u + byte, 8);
    else fuzz_put_code(w, 0x190u + (uint32_t)(byte - 144u), 9);
}

static void fuzz_finish_bits(FuzzBits *w) {
    if (w->have != 0) {
        if (w->len < w->cap) w->buf[w->len++] = (uint8_t)w->acc;
        else w->overflow = 1;
        w->acc = 0u;
        w->have = 0;
    }
}

/* Fixed-Huffman block: literals, then `matches` back-references of the
 * longest length (code 285, distance 1), then end-of-block. */
static size_t build_deflate_fixed(uint8_t *out, size_t cap,
                                  const uint8_t *literals, size_t lit_count,
                                  unsigned matches) {
    FuzzBits w;
    w.buf = out; w.cap = cap; w.len = 0; w.acc = 0u; w.have = 0; w.overflow = 0;
    fuzz_put_bits(&w, 1u, 1);  /* final block */
    fuzz_put_bits(&w, 1u, 2);  /* fixed Huffman */
    for (size_t i = 0; i < lit_count; i++) fuzz_put_literal(&w, literals[i]);
    for (unsigned m = 0; m < matches && !w.overflow; m++) {
        fuzz_put_code(&w, 0xC5u, 8); /* length symbol 285 -> 258 bytes */
        fuzz_put_code(&w, 0u, 5);    /* distance symbol 0 -> distance 1 */
    }
    fuzz_put_code(&w, 0u, 7);        /* end of block */
    fuzz_finish_bits(&w);
    assert(!w.overflow);
    return w.len;
}

/* Single stored (uncompressed) block, as the firmware's own payloads use. */
static size_t build_deflate_stored(uint8_t *out, size_t cap,
                                   const uint8_t *data, size_t n) {
    assert(n <= 0xFFFFu && cap >= n + 5u);
    out[0] = 1u; /* final block, stored type */
    out[1] = (uint8_t)n;
    out[2] = (uint8_t)(n >> 8);
    out[3] = (uint8_t)(~out[1]);
    out[4] = (uint8_t)(~out[2]);
    memcpy(out + 5, data, n);
    return n + 5u;
}

static uint32_t fuzz_crc32(const uint8_t *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        int k;
        crc ^= p[i];
        for (k = 0; k < 8; k++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

static uint32_t fuzz_adler32(const uint8_t *p, size_t n) {
    uint32_t s1 = 1u, s2 = 0u;
    while (n > 0u) {
        size_t k = (n < 5552u) ? n : 5552u;
        n -= k;
        while (k-- > 0u) { s1 += *p++; s2 += s1; }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

static size_t build_gzip(uint8_t *out, size_t cap, const uint8_t *deflated,
                         size_t deflated_len, const uint8_t *plain,
                         size_t plain_len) {
    assert(cap >= deflated_len + 18u);
    out[0] = 0x1Fu; out[1] = 0x8Bu; out[2] = 8u; out[3] = 0u;
    memset(out + 4, 0, 5);  /* MTIME */
    out[8] = 0u;            /* XFL */
    out[9] = 3u;            /* OS = Unix; no name, no comment, no hcrc */
    memcpy(out + 10, deflated, deflated_len);
    size_t at = 10u + deflated_len;
    put32le(out + at, fuzz_crc32(plain, plain_len));
    put32le(out + at + 4u, (uint32_t)plain_len);
    return at + 8u;
}

static size_t build_zlib(uint8_t *out, size_t cap, const uint8_t *deflated,
                         size_t deflated_len, const uint8_t *plain,
                         size_t plain_len) {
    assert(cap >= deflated_len + 6u);
    out[0] = 0x78u; out[1] = 0x9Cu; /* CM=8, FCHECK valid */
    memcpy(out + 2, deflated, deflated_len);
    size_t at = 2u + deflated_len;
    uint32_t adler = fuzz_adler32(plain, plain_len);
    out[at + 0u] = (uint8_t)(adler >> 24);
    out[at + 1u] = (uint8_t)(adler >> 16);
    out[at + 2u] = (uint8_t)(adler >> 8);
    out[at + 3u] = (uint8_t)adler;
    return at + 4u;
}

static size_t build_gzip_full(uint8_t *out, size_t cap, const uint8_t *deflated,
                              size_t deflated_len, const uint8_t *plain,
                              size_t plain_len, uint8_t flags,
                              const uint8_t *extra, size_t extra_len,
                              const char *name, const char *comment,
                              int corrupt_fhcrc) {
    assert(cap >= deflated_len + 256u);
    out[0] = 0x1Fu; out[1] = 0x8Bu; out[2] = 8u; out[3] = flags;
    memset(out + 4, 0, 6); /* MTIME, XFL, OS */
    size_t pos = 10u;

    if (flags & 0x04u) { /* FEXTRA */
        out[pos++] = (uint8_t)(extra_len & 0xFFu);
        out[pos++] = (uint8_t)((extra_len >> 8) & 0xFFu);
        if (extra_len > 0u && extra != NULL) {
            memcpy(out + pos, extra, extra_len);
            pos += extra_len;
        }
    }
    if (flags & 0x08u) { /* FNAME */
        if (name != NULL) {
            size_t nlen = strlen(name) + 1u;
            memcpy(out + pos, name, nlen);
            pos += nlen;
        }
    }
    if (flags & 0x10u) { /* FCOMMENT */
        if (comment != NULL) {
            size_t clen = strlen(comment) + 1u;
            memcpy(out + pos, comment, clen);
            pos += clen;
        }
    }
    if (flags & 0x02u) { /* FHCRC */
        uint32_t hcrc = fuzz_crc32(out, pos) & 0xFFFFu;
        if (corrupt_fhcrc) {
            hcrc ^= 0xFFFFu;
        }
        out[pos++] = (uint8_t)(hcrc & 0xFFu);
        out[pos++] = (uint8_t)((hcrc >> 8) & 0xFFu);
    }

    memcpy(out + pos, deflated, deflated_len);
    pos += deflated_len;

    put32le(out + pos, fuzz_crc32(plain, plain_len));
    put32le(out + pos + 4u, (uint32_t)plain_len);
    return pos + 8u;
}

/* ---- synthetic type-2 ~PSP sealer (tests/native/psp_seal_fixture.h) ---- */

#define FUZZ_KLE_SIZE 0x1000u

/* The shared sealer with this harness's constant fake keys and tag. */
static size_t seal_type2_psp(uint8_t *out, size_t cap, const uint8_t *payload,
                             size_t payload_len, int compressed,
                             uint32_t elf_size) {
    uint8_t cmd1_key[16], vault_key[16], tag_key[16];
    fuzz_fake_key(cmd1_key, 1u);
    fuzz_fake_key(vault_key, 2u);
    fuzz_fake_key(tag_key, 3u);
    return psp_seal_type2(out, cap, payload, payload_len, compressed, elf_size,
                          FUZZ_PSP_TAG, tag_key, vault_key, cmd1_key);
}

static void test_fuzz_decrypt_boundary(unsigned iters) {
    printf("[FUZZ] Testing PSP decryption boundary: ~PSP/~SCE/PBP framing, "
           "KeyStore, inflate, KL4E/KL3E, KIRK dispatch (%u iterations)...\n",
           iters);
    fflush(stdout);

    char json[1024];
    size_t json_len = build_keystore_json(json, sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, json_len, err, sizeof(err)) == NK_PSP_OK);
    assert(nk_keystore_count(ks) == 3u);

    uint8_t elf[256];
    size_t elf_len = build_tiny_elf(elf, sizeof(elf));
    uint8_t sealed[1024];
    size_t sealed_len = seal_type2_psp(sealed, sizeof(sealed), elf, elf_len, 0,
                                        (uint32_t)elf_len);

    /* Self-check: the synthetic container round-trips through production. */
    {
        NkPspCtx ctx;
        NkContainerInfo info;
        uint8_t *out = NULL;
        size_t out_size = 0;
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_probe(&ctx, sealed, sealed_len, &info) == NK_PSP_OK);
        assert(info.kind == NK_CTR_PSP);
        assert(info.tag == FUZZ_PSP_TAG);
        assert(info.compressed == 0);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt(&ctx, sealed, sealed_len, &out, &out_size) ==
               NK_PSP_OK);
        assert(out != NULL && out_size == elf_len);
        assert(memcmp(out, elf, elf_len) == 0);
        free(out);
    }

    /* The sealer reads only the payload_len bytes it is given: a payload that is not a whole
     * number of 16-byte blocks (116 bytes here) seals to the same container whatever follows
     * it in the caller's buffer, and that container still opens to the payload. */
    {
        uint8_t zero_tail[128], noisy_tail[128];
        uint8_t sealed_zero[0x150u + 128u], sealed_noisy[0x150u + 128u];
        NkPspCtx ctx;
        uint8_t *out = NULL;
        size_t out_size = 0;
        assert(elf_len % 16u != 0u && elf_len <= sizeof(zero_tail));
        memset(zero_tail, 0x00, sizeof(zero_tail));
        memset(noisy_tail, 0xA5, sizeof(noisy_tail));
        memcpy(zero_tail, elf, elf_len);
        memcpy(noisy_tail, elf, elf_len);
        size_t zero_len = seal_type2_psp(sealed_zero, sizeof(sealed_zero), zero_tail, elf_len, 0,
                                         (uint32_t)elf_len);
        size_t noisy_len = seal_type2_psp(sealed_noisy, sizeof(sealed_noisy), noisy_tail, elf_len,
                                          0, (uint32_t)elf_len);
        assert(zero_len == noisy_len && zero_len == sealed_len);
        assert(memcmp(sealed_zero, sealed_noisy, zero_len) == 0);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt(&ctx, sealed_noisy, noisy_len, &out, &out_size) ==
               NK_PSP_OK);
        assert(out != NULL && out_size == elf_len);
        assert(memcmp(out, elf, elf_len) == 0);
        free(out);
    }

    /* Declared-extent checks in validate_psp: the probe must refuse each
     * malformed segment table before any decrypt work. The aggregate case
     * passes the per-segment cap but overflows the 256 MiB total. */
    {
        static const struct {
            uint8_t nseg;
            uint32_t seg0;
            uint32_t seg1;
            const char *want;
        } cases[] = {
            {2u, 0x0C000000u, 0x0C000000u, "overflow aggregate extent"},
            {2u, 0xFFFFFFFFu, 0x100u, "declares an impossible size"},
            {0u, 0x100u, 0x100u, "impossible segment count"},
        };
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            uint8_t *bad = (uint8_t *)malloc(sealed_len);
            NkPspCtx ctx;
            NkContainerInfo info;
            assert(bad != NULL);
            memcpy(bad, sealed, sealed_len);
            bad[0x27] = cases[c].nseg;
            put32le(bad + 0x54, cases[c].seg0);
            put32le(bad + 0x58, cases[c].seg1);
            nk_psp_ctx_init(&ctx, ks);
            assert(nk_container_probe(&ctx, bad, sealed_len, &info) == NK_PSP_ERR_FORMAT);
            assert(info.kind == NK_CTR_UNKNOWN);
            assert(strstr(ctx.message, cases[c].want) != NULL);
            free(bad);
        }
    }

    /* A zero-size trailing segment is a valid layout: a ~PSP module may declare
     * segment 1 as 0x0 after a non-empty segment 0. Only the segment count,
     * the per-segment cap and the aggregate extent may refuse a table. */
    {
        uint8_t *zero_tail = (uint8_t *)malloc(sealed_len);
        NkPspCtx ctx;
        NkContainerInfo info;
        assert(zero_tail != NULL);
        memcpy(zero_tail, sealed, sealed_len);
        put32le(zero_tail + 0x58, 0u);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_probe(&ctx, zero_tail, sealed_len, &info) == NK_PSP_OK);
        assert(info.kind == NK_CTR_PSP);
        assert(info.tag == FUZZ_PSP_TAG);
        free(zero_tail);
    }

    uint8_t wrapped[1200];
    uint8_t work[1200];
    uint8_t *mutated;
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        unsigned form = (unsigned)(fuzz_rand32() % 3u);
        size_t seed_len = sealed_len;
        const uint8_t *seed = sealed;
        if (form == 1u) { /* ~SCE outer wrapper */
            memcpy(wrapped, "~SCE", 4);
            put32le(wrapped + 4, 0x10u);
            memcpy(wrapped + 0x10u, sealed, sealed_len);
            seed = wrapped;
            seed_len = 0x10u + sealed_len;
        } else if (form == 2u) { /* PBP package carrying DATA.PSP */
            memset(wrapped, 0, 0x28u);
            memcpy(wrapped, "\0PBP", 4);
            put32le(wrapped + 0x20, 0x28u);
            memcpy(wrapped + 0x28u, sealed, sealed_len);
            seed = wrapped;
            seed_len = 0x28u + sealed_len;
        }
        assert(seed_len <= sizeof(work));
        memcpy(work, seed, seed_len);
        size_t cur_size = seed_len;
        mutate_buffer(work, &cur_size, seed_len);
        /* A truncation shrinks cur_size below seed_len: the parsers get an exact copy. */
        mutated = fuzz_exact_copy(work, cur_size);

        NkPspCtx ctx;
        NkContainerInfo info;
        char entries[4][80];
        int n_entries;
        nk_psp_ctx_init(&ctx, ks);
        (void)nk_container_probe(&ctx, mutated, cur_size, &info);
        nk_psp_ctx_init(&ctx, ks);
        n_entries = nk_container_key_entries(&info, ks, entries, 4);
        assert(n_entries >= 0 && n_entries <= 4);
        nk_psp_ctx_init(&ctx, ks);
        {
            uint8_t *out = NULL;
            size_t out_size = 0;
            int rc = nk_container_decrypt(&ctx, mutated, cur_size, &out, &out_size);
            if (rc == NK_PSP_OK) {
                assert(out != NULL);
                assert(out_size <= 64u * 1024u * 1024u);
                assert(out_size >= 4u && memcmp(out, "\x7f"
                                                        "ELF", 4) == 0);
                accepted++;
            }
            assert(out == NULL || rc == NK_PSP_OK);
            free(out);
        }
        free(mutated);
    }
    nk_keystore_free(ks);
    printf("[FUZZ] Decryption boundary completed: %u/%u decrypted, 0 crashes\n",
           accepted, iters);
    fflush(stdout);
}

/* ---- a file of a game disc image (#3235) ------------------------------- */

/* One of the two user-module tags game discs and firmware both carry, with a
 * fake key: the source rule is what these checks are about, not the key. */
#define FUZZ_DISC_LIBRARY_TAG 0x457B06F0u
#define FUZZ_DISC_SECTOR 2048u
#define FUZZ_DISC_SECTORS 30u

typedef struct FuzzDisc {
    const uint8_t *data;
    size_t size;
} FuzzDisc;

static int fuzz_disc_read_at(void *user, uint64_t offset, void *buf, size_t len) {
    const FuzzDisc *disc = (const FuzzDisc *)user;
    if (offset > disc->size || len > disc->size - (size_t)offset) return -1;
    memcpy(buf, disc->data + (size_t)offset, len);
    return 0;
}

/* The key set of build_keystore_json plus a recipe for FUZZ_DISC_LIBRARY_TAG. */
static NkKeystore *fuzz_disc_keystore(void) {
    uint8_t cmd1[16], vault[16], tag_key[16];
    char cmd1_hex[33], vault_hex[33], tag_hex[33], json[1024], err[256];
    NkKeystore *ks = nk_keystore_create();
    int n;
    fuzz_fake_key(cmd1, 1u);
    fuzz_fake_key(vault, 2u);
    fuzz_fake_key(tag_key, 3u);
    fuzz_hex_encode(cmd1, sizeof(cmd1), cmd1_hex);
    fuzz_hex_encode(vault, sizeof(vault), vault_hex);
    fuzz_hex_encode(tag_key, sizeof(tag_key), tag_hex);
    n = snprintf(json, sizeof(json),
                 "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{"
                 "\"kirk.cmd1.key\":\"%s\","
                 "\"kirk.keyvault.%d\":\"%s\","
                 "\"prx.tag.0x%08X\":{\"code\":%d,\"key\":\"%s\"},"
                 "\"prx.tag.0x%08X\":{\"code\":%d,\"key\":\"%s\"}}}",
                 cmd1_hex, FUZZ_PSP_CODE, vault_hex,
                 (unsigned)FUZZ_PSP_TAG, FUZZ_PSP_CODE, tag_hex,
                 (unsigned)FUZZ_DISC_LIBRARY_TAG, FUZZ_PSP_CODE, tag_hex);
    assert(n > 0 && (size_t)n < sizeof(json) && ks != NULL);
    assert(nk_keystore_load_json(ks, json, (size_t)n, err, sizeof(err)) == NK_PSP_OK);
    return ks;
}

/* A container under FUZZ_DISC_LIBRARY_TAG (or another header tag) whose header
 * declares the given module attribute and decrypt mode. */
static size_t seal_disc_library(uint8_t *out, size_t cap, const uint8_t *payload,
                                size_t payload_len, uint32_t tag, uint16_t attribute,
                                uint8_t decrypt_mode) {
    uint8_t cmd1_key[16], vault_key[16], tag_key[16];
    fuzz_fake_key(cmd1_key, 1u);
    fuzz_fake_key(vault_key, 2u);
    fuzz_fake_key(tag_key, 3u);
    return psp_seal_type2_as(out, cap, payload, payload_len, 0, (uint32_t)payload_len, tag,
                             tag_key, vault_key, cmd1_key, attribute, decrypt_mode);
}

/* A disc image: PVD 16, root 17, PSP_GAME 18, SYSDIR 19, USRDIR 20, UPDATE 21,
 * MODULE 22, PARAM.SFO 23 (left out when disc_id is NULL), `library` at 24 and
 * `other` at 26. SYSDIR/EBOOT.BIN, SYSDIR/LIB.PRX, SYSDIR/UPDATE/EBOOT.BIN and
 * USRDIR/MODULE/LIB.PRX all name the library's extent, so the same bytes are
 * offered at each path; USRDIR/MODULE/OTHER.PRX names `other`. Synthetic bytes
 * only. */
static size_t build_fuzz_disc(uint8_t *image, size_t cap, const char *disc_id,
                              const uint8_t *library, size_t library_len,
                              const uint8_t *other, size_t other_len) {
    enum { ROOT = 17, GAME = 18, SYSDIR = 19, USRDIR = 20, UPDATE = 21, MODULE = 22,
           SFO = 23, FILE0 = 24 };
    static const uint8_t dot = 0, dotdot = 1;
    size_t total = (size_t)FUZZ_DISC_SECTORS * FUZZ_DISC_SECTOR;
    uint8_t sfo[256];
    size_t sfo_size = disc_id != NULL
        ? psp_seal_sfo(sfo, sizeof(sfo), "UG", disc_id, "Synthetic disc") : 0u;
    uint8_t *dir;
    size_t off;
    assert(cap >= total && library_len <= 2u * FUZZ_DISC_SECTOR &&
           other_len <= 2u * FUZZ_DISC_SECTOR);
    memset(image, 0, total);
    dir = image + 16u * FUZZ_DISC_SECTOR;
    dir[0] = 1u;
    memcpy(dir + 1, "CD001", 5);
    dir[6] = 1u;
    append_iso_record(dir + 156, &dot, 1, ROOT, FUZZ_DISC_SECTOR, true);

    dir = image + (size_t)ROOT * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, ROOT, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, ROOT, FUZZ_DISC_SECTOR, true);
    append_iso_record(dir + off, "PSP_GAME", 8, GAME, FUZZ_DISC_SECTOR, true);

    dir = image + (size_t)GAME * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, GAME, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, ROOT, FUZZ_DISC_SECTOR, true);
    if (sfo_size != 0u) {
        off += append_iso_record(dir + off, "PARAM.SFO;1", 11, SFO, (uint32_t)sfo_size, false);
        memcpy(image + (size_t)SFO * FUZZ_DISC_SECTOR, sfo, sfo_size);
    }
    off += append_iso_record(dir + off, "SYSDIR", 6, SYSDIR, FUZZ_DISC_SECTOR, true);
    append_iso_record(dir + off, "USRDIR", 6, USRDIR, FUZZ_DISC_SECTOR, true);

    dir = image + (size_t)SYSDIR * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, SYSDIR, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, GAME, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, "EBOOT.BIN;1", 11, FILE0, (uint32_t)library_len, false);
    off += append_iso_record(dir + off, "LIB.PRX;1", 9, FILE0, (uint32_t)library_len, false);
    append_iso_record(dir + off, "UPDATE", 6, UPDATE, FUZZ_DISC_SECTOR, true);

    dir = image + (size_t)UPDATE * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, UPDATE, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, SYSDIR, FUZZ_DISC_SECTOR, true);
    append_iso_record(dir + off, "EBOOT.BIN;1", 11, FILE0, (uint32_t)library_len, false);

    dir = image + (size_t)USRDIR * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, USRDIR, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, GAME, FUZZ_DISC_SECTOR, true);
    append_iso_record(dir + off, "MODULE", 6, MODULE, FUZZ_DISC_SECTOR, true);

    dir = image + (size_t)MODULE * FUZZ_DISC_SECTOR;
    off = append_iso_record(dir, &dot, 1, MODULE, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, &dotdot, 1, USRDIR, FUZZ_DISC_SECTOR, true);
    off += append_iso_record(dir + off, "LIB.PRX;1", 9, FILE0, (uint32_t)library_len, false);
    append_iso_record(dir + off, "OTHER.PRX;1", 11, FILE0 + 2, (uint32_t)other_len, false);

    memcpy(image + (size_t)FILE0 * FUZZ_DISC_SECTOR, library, library_len);
    memcpy(image + (size_t)(FILE0 + 2) * FUZZ_DISC_SECTOR, other, other_len);
    return total;
}

/* Whether a disc path names something at or below PSP_GAME/SYSDIR/UPDATE. */
static bool fuzz_path_in_update(const char *path) {
    static const char prefix[] = "PSP_GAME/SYSDIR/UPDATE";
    size_t n = sizeof(prefix) - 1u;
    if (strlen(path) < n) return false;
    for (size_t i = 0; i < n; i++) {
        char c = path[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c != prefix[i]) return false;
    }
    return path[n] == '\0' || path[n] == '/';
}

static int fuzz_disc_member(const NkKeystore *ks, const uint8_t *image, size_t size,
                            const char *member, uint8_t **out, size_t *out_size,
                            char *message, size_t message_size) {
    FuzzDisc disc = { image, size };
    NkPsarSource source = { fuzz_disc_read_at, &disc, size };
    NkPspCtx ctx;
    int rc;
    nk_psp_ctx_init(&ctx, ks);
    rc = nk_container_decrypt_disc_member(&ctx, &source, member, out, out_size);
    if (message != NULL && message_size > 0u) snprintf(message, message_size, "%s", ctx.message);
    assert((rc == NK_PSP_OK) == (*out != NULL));
    return rc;
}

/* The source rule of the disc route: a library module read from PSP_GAME/USRDIR of a game
 * disc image opens; the same bytes as loose bytes, under PSP_GAME/SYSDIR, in the disc's
 * UPDATE folder or on an image with no game identity do not; a kernel or VSH header does
 * not; another listed tag does not. Then mutated images and paths: no crash, no read
 * outside the image, and nothing decrypts from UPDATE whatever the image says. */
static void test_fuzz_disc_member(unsigned iters) {
    static uint8_t image[FUZZ_DISC_SECTORS * FUZZ_DISC_SECTOR];
    static uint8_t work[FUZZ_DISC_SECTORS * FUZZ_DISC_SECTOR];
    static const char *const members[] = {
        "PSP_GAME/USRDIR/MODULE/LIB.PRX", "PSP_GAME/USRDIR/MODULE/OTHER.PRX",
        "PSP_GAME/SYSDIR/LIB.PRX", "PSP_GAME/SYSDIR/EBOOT.BIN",
        "PSP_GAME/SYSDIR/UPDATE/EBOOT.BIN", "psp_game/sysdir/update/eboot.bin",
        "PSP_GAME/USRDIR/../SYSDIR/UPDATE/EBOOT.BIN", "PSP_GAME/USRDIR/MODULE",
        "PSP_GAME/USRDIR/MODULE/NONE.PRX", "PSP_GAME/USRDIR", "", "/", "PSP_GAME\\USRDIR\\X.PRX",
    };
    NkKeystore *ks = fuzz_disc_keystore();
    uint8_t elf[256], library[1024], sce[1024 + 0x40], other[1024];
    size_t elf_len = build_tiny_elf(elf, sizeof(elf));
    size_t library_len, sce_len, other_len, size;
    uint8_t *out = NULL;
    size_t out_size = 0;
    char message[256];
    unsigned accepted = 0;

    printf("[FUZZ] Testing the disc-file decryption boundary (%u iterations)...\n", iters);
    fflush(stdout);

    library_len = seal_disc_library(library, sizeof(library), elf, elf_len,
                                    FUZZ_DISC_LIBRARY_TAG, 0x0006u, 4u);
    /* The ~SCE outer header the disc libraries carry. */
    memset(sce, 0, 0x40u);
    memcpy(sce, "~SCE", 4);
    put32le(sce + 4, 0x40u);
    memcpy(sce + 0x40u, library, library_len);
    sce_len = library_len + 0x40u;

    /* From PSP_GAME/USRDIR of a game disc image: opened, wrapped or bare, any letter case. */
    size = build_fuzz_disc(image, sizeof(image), "TEST93235", sce, sce_len, library, library_len);
    assert(fuzz_disc_member(ks, image, size, "PSP_GAME/USRDIR/MODULE/LIB.PRX", &out, &out_size,
                            NULL, 0) == NK_PSP_OK);
    assert(out_size == elf_len && memcmp(out, elf, elf_len) == 0);
    free(out);
    assert(fuzz_disc_member(ks, image, size, "psp_game/usrdir/module/other.prx", &out, &out_size,
                            NULL, 0) == NK_PSP_OK);
    assert(out_size == elf_len && memcmp(out, elf, elf_len) == 0);
    free(out);

    /* The same bytes held by the caller: refused before any key lookup, though the key
       store holds a recipe for the tag. */
    {
        NkPspCtx ctx;
        NkContainerInfo info;
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt(&ctx, sce, sce_len, &out, &out_size) == NK_PSP_ERR_FIRMWARE);
        assert(out == NULL && ctx.missing_entry[0] == '\0');
        assert(strstr(ctx.message, "only when it reads it from PSP_GAME/USRDIR") != NULL);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt(&ctx, library, library_len, &out, &out_size) ==
               NK_PSP_ERR_FIRMWARE);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_probe(&ctx, library, library_len, &info) == NK_PSP_ERR_FIRMWARE);
    }

    /* On the disc but outside PSP_GAME/USRDIR; and the UPDATE folder, by path alone. */
    assert(fuzz_disc_member(ks, image, size, "PSP_GAME/SYSDIR/LIB.PRX", &out, &out_size,
                            message, sizeof(message)) == NK_PSP_ERR_FIRMWARE);
    assert(strstr(message, "only when it reads it from PSP_GAME/USRDIR") != NULL);
    assert(fuzz_disc_member(ks, image, size, "PSP_GAME/SYSDIR/EBOOT.BIN", &out, &out_size,
                            NULL, 0) == NK_PSP_ERR_FIRMWARE);
    for (unsigned i = 4u; i <= 5u; i++) {
        assert(fuzz_disc_member(ks, image, size, members[i], &out, &out_size, message,
                                sizeof(message)) == NK_PSP_ERR_FIRMWARE);
        assert(strstr(message, "PSP_GAME/SYSDIR/UPDATE holds") != NULL);
    }
    /* By path alone: the image is never read (this source fails every read). */
    {
        FuzzDisc none = { NULL, 0 };
        NkPsarSource source = { fuzz_disc_read_at, &none, 0 };
        NkPspCtx ctx;
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt_disc_member(&ctx, &source, members[4], &out, &out_size) ==
               NK_PSP_ERR_FIRMWARE);
        nk_psp_ctx_init(&ctx, ks);
        assert(nk_container_decrypt_disc_member(&ctx, &source, members[0], &out, &out_size) ==
               NK_PSP_ERR_FORMAT);
    }
    /* Paths that are not one plain file below the program folders. */
    assert(fuzz_disc_member(ks, image, size, members[6], &out, &out_size, NULL, 0) ==
           NK_PSP_ERR_FORMAT);
    assert(fuzz_disc_member(ks, image, size, members[7], &out, &out_size, NULL, 0) ==
           NK_PSP_ERR_INPUT);
    assert(fuzz_disc_member(ks, image, size, members[8], &out, &out_size, NULL, 0) ==
           NK_PSP_ERR_INPUT);
    for (unsigned i = 9u; i < sizeof(members) / sizeof(members[0]); i++) {
        assert(fuzz_disc_member(ks, image, size, members[i], &out, &out_size, NULL, 0) ==
               NK_PSP_ERR_FORMAT);
    }

    /* An image with no PSP_GAME/PARAM.SFO is not read as a game disc. */
    size = build_fuzz_disc(image, sizeof(image), NULL, sce, sce_len, library, library_len);
    assert(fuzz_disc_member(ks, image, size, members[0], &out, &out_size, message,
                            sizeof(message)) == NK_PSP_ERR_FIRMWARE);
    assert(strstr(message, "it is not read as a game disc") != NULL);

    /* A library tag whose header declares kernel or VSH mode, or no user-module mode. */
    {
        static const struct { uint16_t attribute; uint8_t mode; } not_user[] = {
            { 0x1006u, 4u }, { 0x0800u, 4u }, { 0x0006u, 2u }, { 0x0006u, 3u }, { 0x0000u, 0u },
        };
        for (unsigned i = 0; i < sizeof(not_user) / sizeof(not_user[0]); i++) {
            other_len = seal_disc_library(other, sizeof(other), elf, elf_len,
                                          FUZZ_DISC_LIBRARY_TAG, not_user[i].attribute,
                                          not_user[i].mode);
            size = build_fuzz_disc(image, sizeof(image), "TEST93235", sce, sce_len, other,
                                   other_len);
            assert(fuzz_disc_member(ks, image, size, members[1], &out, &out_size, message,
                                    sizeof(message)) == NK_PSP_ERR_FIRMWARE);
            assert(strstr(message, "is not a plain user-mode library module") != NULL);
        }
    }

    /* Every other listed tag is refused from a game disc as from anywhere. */
    for (size_t i = 0; i < nk_psp_firmware_tag_count; i++) {
        uint32_t tag = nk_psp_firmware_tags[i].tag;
        bool library_tag = false;
        for (size_t k = 0; k < nk_psp_disc_library_tag_count; k++) {
            library_tag = library_tag || nk_psp_disc_library_tags[k].tag == tag;
        }
        other_len = seal_disc_library(other, sizeof(other), elf, elf_len, tag, 0x0006u, 4u);
        {
            NkPspCtx ctx;
            nk_psp_ctx_init(&ctx, ks);
            assert(nk_container_decrypt(&ctx, other, other_len, &out, &out_size) ==
                   NK_PSP_ERR_FIRMWARE);
        }
        if (library_tag) continue;
        size = build_fuzz_disc(image, sizeof(image), "TEST93235", sce, sce_len, other, other_len);
        assert(fuzz_disc_member(ks, image, size, members[1], &out, &out_size, NULL, 0) ==
               NK_PSP_ERR_FIRMWARE);
    }
    /* The two library tags are both in the refusal list. */
    for (size_t k = 0; k < nk_psp_disc_library_tag_count; k++) {
        bool listed = false;
        for (size_t i = 0; i < nk_psp_firmware_tag_count; i++) {
            listed = listed || nk_psp_firmware_tags[i].tag == nk_psp_disc_library_tags[k].tag;
        }
        assert(listed);
    }
    assert(nk_psp_disc_library_tag_count == 2u);

    /* Mutated images and paths. */
    size = build_fuzz_disc(image, sizeof(image), "TEST93235", sce, sce_len, library, library_len);
    for (unsigned i = 0; i < iters; i++) {
        size_t cur_size = size;
        const char *member = members[fuzz_rand32() % (sizeof(members) / sizeof(members[0]))];
        char path[96];
        uint8_t *mutated;
        int rc;
        memcpy(work, image, size);
        if (fuzz_rand32() % 4u != 0u) {
            /* Mostly inside the descriptor, directory and header sectors. */
            unsigned edits = (fuzz_rand32() % 4u) + 1u;
            for (unsigned e = 0; e < edits; e++) {
                size_t at = (16u + fuzz_rand32() % 14u) * FUZZ_DISC_SECTOR + fuzz_rand32() % 0x160u;
                work[at] = (uint8_t)fuzz_rand32();
            }
        } else {
            mutate_buffer(work, &cur_size, size);
        }
        snprintf(path, sizeof(path), "%s", member);
        if (fuzz_rand32() % 8u == 0u && path[0] != '\0') {
            path[fuzz_rand32() % strlen(path)] = (char)(fuzz_rand32() % 0x80u);
        }
        mutated = fuzz_exact_copy(work, cur_size);
        out = NULL;
        out_size = 0;
        rc = fuzz_disc_member(ks, mutated, cur_size, path, &out, &out_size, NULL, 0);
        if (rc == NK_PSP_OK) {
            assert(out_size >= 4u && memcmp(out, "\x7f" "ELF", 4) == 0);
            /* Nothing opens through the UPDATE folder's name, whatever the image holds. */
            assert(!fuzz_path_in_update(path));
            accepted++;
        }
        free(out);
        free(mutated);
    }
    nk_keystore_free(ks);
    printf("[FUZZ] Disc-file boundary completed: %u/%u decrypted, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* ---- KeyStore JSON loader --------------------------------------------- */

static void test_fuzz_keystore(unsigned iters) {
    printf("[FUZZ] Testing KeyStore JSON loader (%u iterations)...\n", iters);
    fflush(stdout);

    char seed[1024];
    size_t seed_len = build_keystore_json(seed, sizeof(seed));
    const char *path = SR_SELFTEST_BUILD_ROOT "/fuzz_test_keystore.json";
    char err[256];
    {
        NkKeystore *ks = nk_keystore_create();
        assert(ks != NULL);
        assert(nk_keystore_load_json(ks, seed, seed_len, err, sizeof(err)) ==
               NK_PSP_OK);
        nk_keystore_free(ks);
    }

    /* Ceiling: the file is rejected outright past 64 KiB, never truncated. */
    {
        char *big = (char *)malloc(NK_KEYSTORE_MAX_BYTES + 2u);
        NkKeystore *ks = nk_keystore_create();
        assert(big != NULL && ks != NULL);
        memset(big, ' ', NK_KEYSTORE_MAX_BYTES + 1u);
        assert(nk_keystore_load_json(ks, big, NK_KEYSTORE_MAX_BYTES + 1u, err,
                                     sizeof(err)) != NK_PSP_OK);
        assert(nk_keystore_count(ks) == 0u);
        nk_keystore_free(ks);
        free(big);
    }

    uint8_t *mutated = (uint8_t *)malloc(4096u);
    assert(mutated != NULL);
    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        size_t cur_size = seed_len;
        memcpy(mutated, seed, seed_len);
        mutate_buffer(mutated, &cur_size, 4096u);

        NkKeystore *ks = nk_keystore_create();
        assert(ks != NULL);
        if (nk_keystore_load_json(ks, (const char *)mutated, cur_size, err,
                                  sizeof(err)) == NK_PSP_OK) {
            const uint8_t *value = NULL;
            size_t value_len = 0;
            assert(nk_keystore_count(ks) <= NK_KEYSTORE_MAX_ENTRIES);
            if (nk_keystore_get(ks, "kirk.cmd1.key", &value, &value_len) == 0) {
                /* Entry lengths are validated at load: never anything else. */
                assert(value_len == 16u || value_len == 20u || value_len == 21u);
            }
            accepted++;
        }
        nk_keystore_free(ks);

        if ((i % 8u) == 0u) { /* the file route as well as the buffer route */
            write_file_bytes(path, mutated, cur_size);
            NkKeystore *fks = nk_keystore_create();
            assert(fks != NULL);
            (void)nk_keystore_load_file(fks, path, err, sizeof(err));
            nk_keystore_free(fks);
        }
    }
    remove(path);
    free(mutated);
    printf("[FUZZ] KeyStore JSON completed: %u/%u accepted, 0 crashes\n",
           accepted, iters);
    fflush(stdout);
}

/* ---- inflate (raw DEFLATE / zlib / gzip) ------------------------------ */


static void test_nk_psp_inflate_unit(void) {
    printf("[UNIT] Testing nk_psp_inflate error paths and spec conformance...\n");
    fflush(stdout);

    uint8_t plain[16];
    for (size_t i = 0; i < sizeof(plain); i++) plain[i] = (uint8_t)(i * 7u + 3u);

    uint8_t deflated[512];
    size_t deflated_len = build_deflate_fixed(deflated, sizeof(deflated), plain,
                                             sizeof(plain), 0u);
    uint8_t stored[128];
    size_t stored_len = build_deflate_stored(stored, sizeof(stored), plain,
                                            sizeof(plain));
    uint8_t zlibbed[512];
    size_t zlibbed_len = build_zlib(zlibbed, sizeof(zlibbed), deflated,
                                    deflated_len, plain, sizeof(plain));
    uint8_t gzipped[512];
    size_t gzipped_len = build_gzip(gzipped, sizeof(gzipped), deflated,
                                    deflated_len, plain, sizeof(plain));

    uint8_t *out = NULL;
    size_t out_len = 0;
    char err[128];

    /* 1. Invalid Arguments & Null Handling */
    assert(nk_psp_inflate(NULL, 10, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
    assert(nk_psp_inflate(deflated, 10, NULL, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
    assert(nk_psp_inflate(deflated, 10, &out, NULL, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
    assert(nk_psp_inflate(deflated, 0, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
    assert(out == NULL && out_len == 0u);
    /* Safely handles NULL err buffer or 0 err_len */
    assert(nk_psp_inflate(NULL, 10, &out, &out_len, 0, FUZZ_INFLATE_CAP, NULL, 0) == NK_INFLATE_ERR_FORMAT);

    /* 2. Raw DEFLATE & Stored Blocks */
    /* Happy path: raw DEFLATE fixed */
    assert(nk_psp_inflate(deflated, deflated_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
    assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
    free(out); out = NULL; out_len = 0;

    /* Happy path: raw DEFLATE stored block */
    assert(nk_psp_inflate(stored, stored_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
    assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
    free(out); out = NULL; out_len = 0;

    /* Stored block with invalid length complement */
    {
        uint8_t bad_stored[128];
        memcpy(bad_stored, stored, stored_len);
        bad_stored[3] ^= 0xFFu;
        assert(nk_psp_inflate(bad_stored, stored_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "stored block length mismatch") != NULL);
    }

    /* Truncated stored block header & payload */
    assert(nk_psp_inflate(stored, 3, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_TRUNCATED);
    assert(nk_psp_inflate(stored, 8, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_TRUNCATED);

    /* Invalid DEFLATE block type (btype = 3) */
    {
        uint8_t bad_btype[1] = { 0x06u }; /* final bit = 0, btype = 11b (3) */
        assert(nk_psp_inflate(bad_btype, sizeof(bad_btype), &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "invalid deflate block type") != NULL);
    }

    /* Distance code too far back (referencing data before start of output) */
    {
        FuzzBits w;
        uint8_t bad_dist[64];
        w.buf = bad_dist; w.cap = sizeof(bad_dist); w.len = 0; w.acc = 0u; w.have = 0; w.overflow = 0;
        fuzz_put_bits(&w, 1u, 1);    /* final block */
        fuzz_put_bits(&w, 1u, 2);    /* fixed Huffman */
        fuzz_put_code(&w, 0xC5u, 8); /* length symbol 285 -> 258 bytes */
        fuzz_put_code(&w, 0u, 5);    /* distance symbol 0 -> distance 1, but output length is 0! */
        fuzz_put_code(&w, 0u, 7);    /* EOB */
        fuzz_finish_bits(&w);
        assert(nk_psp_inflate(bad_dist, w.len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "distance too far back") != NULL);
    }

    /* 3. Zlib Wrapper & Fallback */
    /* Happy path: zlib */
    assert(nk_psp_inflate(zlibbed, zlibbed_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
    assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
    free(out); out = NULL; out_len = 0;

    /* Preset dictionary unsupported */
    {
        uint8_t bad_zlib[512];
        memcpy(bad_zlib, zlibbed, zlibbed_len);
        bad_zlib[1] = 0x7Du; /* FDICT set (0x787D % 31 == 0, FDICT bit 5 set) */
        assert(nk_psp_inflate(bad_zlib, zlibbed_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "zlib preset dictionary is not supported") != NULL);
    }

    /* Adler32 checksum mismatch */
    {
        uint8_t bad_adler[512];
        memcpy(bad_adler, zlibbed, zlibbed_len);
        bad_adler[zlibbed_len - 1] ^= 0xFFu;
        assert(nk_psp_inflate(bad_adler, zlibbed_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_CHECKSUM);
        assert(out == NULL && strstr(err, "zlib adler32 mismatch") != NULL);
    }


    /* Zlib header-like stream that fails zlib decode, but falls back to raw DEFLATE */
    {
        uint8_t zlib_like_raw[256];
        memset(zlib_like_raw, 0, sizeof(zlib_like_raw));
        zlib_like_raw[0] = 0x78u; /* non-final stored block: BFINAL=0, BTYPE=00 */
        zlib_like_raw[1] = 0x9Cu; /* len16 low = 156 */
        zlib_like_raw[2] = 0x00u; /* len16 high = 0 */
        zlib_like_raw[3] = 0x63u; /* nlen16 low = ~156 */
        zlib_like_raw[4] = 0xFFu; /* nlen16 high = ~0 */
        /* 156 bytes payload */
        for (size_t i = 0; i < 156; i++) zlib_like_raw[5 + i] = (uint8_t)(i & 0xFF);
        /* final stored block */
        zlib_like_raw[161] = 0x01u; /* BFINAL=1, BTYPE=00 */
        zlib_like_raw[162] = 0x01u; /* len16 = 1 */
        zlib_like_raw[163] = 0x00u;
        zlib_like_raw[164] = 0xFEu; /* nlen16 = ~1 */
        zlib_like_raw[165] = 0xFFu;
        zlib_like_raw[166] = 0x42u;

        assert(nk_psp_inflate(zlib_like_raw, 167, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
        assert(out != NULL && out_len == 157u && out[156] == 0x42u);
        free(out); out = NULL; out_len = 0;
    }

    /* A zlib header whose body fails, and whose raw retry fails differently:
     * the zlib attempt reads 07 (final block of the reserved type 3, FORMAT)
     * and the raw retry a stored block of 0x79C bytes cut after one
     * (TRUNCATED). The code returned is the zlib attempt's, so the message is
     * its own; it used to carry the raw retry's "truncated stored block". */
    {
        static const uint8_t zlib_bad_body[6] = {0x78u, 0x9Cu, 0x07u, 0x63u, 0xF8u, 0x00u};
        err[0] = '\0';
        assert(nk_psp_inflate(zlib_bad_body, sizeof(zlib_bad_body), &out, &out_len, 0,
                              FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && out_len == 0u);
        assert(strstr(err, "invalid deflate block type") != NULL);
        assert(strstr(err, "truncated") == NULL);
    }

    /* Raw DEFLATE beginning 08 3C: the zlib header test passes and the FDICT
     * bit (byte 1, bit 5) is set, but the bytes are valid raw DEFLATE: a
     * non-final stored block of 60 bytes, then an empty final stored block.
     * It must decode and must not be refused as a preset-dictionary stream. */
    {
        uint8_t raw_08_3c[70];
        memset(raw_08_3c, 0, sizeof(raw_08_3c));
        raw_08_3c[0] = 0x08u; /* stored block, BFINAL = 0 */
        raw_08_3c[1] = 0x3Cu; /* LEN low; also zlib FLG with FDICT set */
        raw_08_3c[2] = 0x00u; /* LEN high: LEN = 60 */
        raw_08_3c[3] = 0xC3u; /* NLEN low */
        raw_08_3c[4] = 0xFFu; /* NLEN high: ~60 */
        for (size_t i = 0; i < 60; i++) raw_08_3c[5 + i] = (uint8_t)('A' + (i % 26));
        raw_08_3c[65] = 0x01u; /* final stored block, BFINAL = 1 */
        raw_08_3c[66] = 0x00u; /* LEN = 0 */
        raw_08_3c[67] = 0x00u;
        raw_08_3c[68] = 0xFFu; /* NLEN = ~0 */
        raw_08_3c[69] = 0xFFu;

        assert(nk_psp_inflate(raw_08_3c, sizeof(raw_08_3c), &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
        assert(out != NULL && out_len == 60u && out[0] == 'A' && out[59] == (uint8_t)('A' + (59 % 26)));
        free(out); out = NULL; out_len = 0;
    }

    /* 4. Gzip Wrapper & Optional Header Flags */
    /* Unsupported compression method */
    {
        uint8_t bad_gz[512];
        memcpy(bad_gz, gzipped, gzipped_len);
        bad_gz[2] = 9u;
        assert(nk_psp_inflate(bad_gz, gzipped_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "unsupported gzip compression method") != NULL);
    }

    /* Reserved gzip header bits set */
    {
        uint8_t bad_gz[512];
        memcpy(bad_gz, gzipped, gzipped_len);
        bad_gz[3] = 0xE0u;
        assert(nk_psp_inflate(bad_gz, gzipped_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_FORMAT);
        assert(out == NULL && strstr(err, "gzip header reserved bits set") != NULL);
    }

    /* Trailer CRC32 mismatch */
    {
        uint8_t bad_gz[512];
        memcpy(bad_gz, gzipped, gzipped_len);
        bad_gz[gzipped_len - 8] ^= 0xFFu;
        assert(nk_psp_inflate(bad_gz, gzipped_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_CHECKSUM);
        assert(out == NULL && strstr(err, "gzip crc or size mismatch") != NULL);
    }

    /* Trailer ISIZE mismatch */
    {
        uint8_t bad_gz[512];
        memcpy(bad_gz, gzipped, gzipped_len);
        bad_gz[gzipped_len - 1] ^= 0xFFu;
        assert(nk_psp_inflate(bad_gz, gzipped_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_CHECKSUM);
        assert(out == NULL && strstr(err, "gzip crc or size mismatch") != NULL);
    }

    /* Gzip optional fields: FEXTRA, FNAME, FCOMMENT, FHCRC */
    {
        uint8_t extra_data[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
        uint8_t gz_full[1024];
        /* Flags: FHCRC (0x02) | FEXTRA (0x04) | FNAME (0x08) | FCOMMENT (0x10) = 0x1E */
        size_t gz_full_len = build_gzip_full(gz_full, sizeof(gz_full), deflated, deflated_len,
                                             plain, sizeof(plain), 0x1Eu, extra_data, 4u,
                                             "hello.txt", "a test comment", 0);
        assert(nk_psp_inflate(gz_full, gz_full_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
        assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
        free(out); out = NULL; out_len = 0;

        /* Test FHCRC mismatch */
        size_t gz_bad_hcrc_len = build_gzip_full(gz_full, sizeof(gz_full), deflated, deflated_len,
                                                  plain, sizeof(plain), 0x1Eu, extra_data, 4u,
                                                  "hello.txt", "a test comment", 1);
        assert(nk_psp_inflate(gz_full, gz_bad_hcrc_len, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_CHECKSUM);
        assert(out == NULL && strstr(err, "gzip header crc mismatch") != NULL);

        /* Test truncated FNAME/FCOMMENT string */
        uint8_t gz_trunc_str[1024];
        memcpy(gz_trunc_str, gz_full, gz_full_len);
        assert(nk_psp_inflate(gz_trunc_str, 20, &out, &out_len, 0, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_ERR_TRUNCATED);
    }

    /* 5. Capacity Limit & Expectations */
    /* Capacity lower than uncompressed output length */
    assert(nk_psp_inflate(gzipped, gzipped_len, &out, &out_len, 0, 8u, err, sizeof(err)) == NK_INFLATE_ERR_OVERFLOW);
    assert(out == NULL && strstr(err, "output exceeds limit") != NULL);

    /* Custom expectation hints */
    assert(nk_psp_inflate(gzipped, gzipped_len, &out, &out_len, 4u, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
    assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
    free(out); out = NULL; out_len = 0;

    assert(nk_psp_inflate(gzipped, gzipped_len, &out, &out_len, 1024u, FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
    assert(out != NULL && out_len == sizeof(plain) && memcmp(out, plain, sizeof(plain)) == 0);
    free(out); out = NULL; out_len = 0;
}

static void test_fuzz_inflate(unsigned iters) {
    test_nk_psp_inflate_unit();
    printf("[FUZZ] Testing inflate: raw DEFLATE, zlib and gzip (%u iterations)...\n",
           iters);
    fflush(stdout);

    uint8_t plain[64];
    for (size_t i = 0; i < sizeof(plain); i++) plain[i] = (uint8_t)(i * 7u + 3u);

    uint8_t deflated[2048];
    size_t deflated_len = build_deflate_fixed(deflated, sizeof(deflated), plain,
                                             16u, 0u);
    uint8_t gzipped[2100];
    size_t gzipped_len = build_gzip(gzipped, sizeof(gzipped), deflated,
                                    deflated_len, plain, 16u);
    uint8_t zlibbed[2100];
    size_t zlibbed_len = build_zlib(zlibbed, sizeof(zlibbed), deflated,
                                    deflated_len, plain, 16u);
    uint8_t stored[128];
    size_t stored_len = build_deflate_stored(stored, sizeof(stored), plain, 16u);
    uint8_t gz_stored[160];
    size_t gz_stored_len = build_gzip(gz_stored, sizeof(gz_stored), stored,
                                      stored_len, plain, 16u);
    /* Expansion bomb: 1200 back-references, 302 KiB out of ~2 KiB. */
    uint8_t bomb[2048];
    size_t bomb_len = build_deflate_fixed(bomb, sizeof(bomb), plain, 1u, 1200u);

    struct { const uint8_t *data; size_t size; } seeds[5];
    seeds[0].data = deflated; seeds[0].size = deflated_len;
    seeds[1].data = gzipped;  seeds[1].size = gzipped_len;
    seeds[2].data = zlibbed;  seeds[2].size = zlibbed_len;
    seeds[3].data = gz_stored; seeds[3].size = gz_stored_len;
    seeds[4].data = bomb;     seeds[4].size = bomb_len;

    char err[128];
    /* Fixed expectations: a well-formed stream decodes, a bomb is refused. */
    {
        uint8_t *out = NULL;
        size_t out_len = 0;
        assert(nk_psp_inflate(gzipped, gzipped_len, &out, &out_len, 0u,
                              FUZZ_INFLATE_CAP, err, sizeof(err)) == NK_INFLATE_OK);
        assert(out_len == 16u);
        assert(memcmp(out, plain, 16u) == 0);
        free(out);
        out = NULL;
        out_len = 0;
        assert(nk_psp_inflate(bomb, bomb_len, &out, &out_len, 0u,
                              FUZZ_INFLATE_CAP, err, sizeof(err)) ==
               NK_INFLATE_ERR_OVERFLOW);
        assert(out == NULL && out_len == 0u);
    }
    /* A zlib-looking input shorter than a zlib stream is refused as
     * truncated; the header flags byte is never read past the input. */
    {
        static const uint8_t short_zlib[4] = {0x78u, 0x9Cu, 0x00u, 0x20u};
        uint8_t *out = NULL;
        size_t out_len = 0;
        assert(nk_psp_inflate(short_zlib, sizeof(short_zlib), &out, &out_len, 0u,
                              FUZZ_INFLATE_CAP, err, sizeof(err)) ==
               NK_INFLATE_ERR_TRUNCATED);
        assert(out == NULL && out_len == 0u);
    }

    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        unsigned pick = (unsigned)(fuzz_rand32() % 5u);
        size_t seed_size = seeds[pick].size;
        uint8_t *work = (uint8_t *)malloc(seed_size);
        assert(work != NULL);
        memcpy(work, seeds[pick].data, seed_size);
        size_t cur_size = seed_size;
        mutate_buffer(work, &cur_size, seed_size);
        /* A truncation shrinks cur_size below seed_size: the decoder gets an exact copy. */
        uint8_t *mutated = fuzz_exact_copy(work, cur_size);
        free(work);

        uint8_t *out = NULL;
        size_t out_len = 0;
        int rc = nk_psp_inflate(mutated, cur_size, &out, &out_len, 0u,
                                FUZZ_INFLATE_CAP, err, sizeof(err));
        if (rc == NK_INFLATE_OK) {
            assert(out != NULL);
            assert(out_len <= FUZZ_INFLATE_CAP); /* the declared ceiling */
            accepted++;
        } else {
            assert(out == NULL && out_len == 0u);
        }
        free(out);
        free(mutated);
    }
    printf("[FUZZ] Inflate completed: %u/%u decoded, 0 crashes\n", accepted, iters);
    fflush(stdout);
}

/* ---- KIRK command dispatch on attacker-controlled headers -------------- */

/* A key file carrying every ECDSA entry the KeyStore accepts must satisfy an
 * ECDSA-signed CMD1 block: the curve loads, and a fake signature then fails
 * the integrity check. Before the fix, load_curve asked for kirk.ecdsa.p1 /
 * a1, names the KeyStore rejects, so this path always reported a missing key. */
static void test_kirk_ecdsa_curve_names(void) {
    printf("[FUZZ] Testing that an ECDSA key file satisfies the KIRK curve loader...\n");
    fflush(stdout);
    static const char *const names20[] = {
        "kirk.ecdsa.p", "kirk.ecdsa.a", "kirk.ecdsa.b1", "kirk.ecdsa.b2",
        "kirk.ecdsa.gx1", "kirk.ecdsa.gy1", "kirk.ecdsa.gx2", "kirk.ecdsa.gy2",
        "kirk.ecdsa.px1", "kirk.ecdsa.py1"};
    static const char *const names21[] = {"kirk.ecdsa.n1", "kirk.ecdsa.n2"};
    char json[2048];
    uint8_t cmd1[16];
    char cmd1_hex[33];
    fuzz_fake_key(cmd1, 1u);
    fuzz_hex_encode(cmd1, sizeof(cmd1), cmd1_hex);
    int n = snprintf(json, sizeof(json),
                     "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{"
                     "\"kirk.cmd1.key\":\"%s\"", cmd1_hex);
    assert(n > 0 && (size_t)n < sizeof(json));
    for (size_t i = 0; i < sizeof(names20) / sizeof(names20[0]); i++) {
        uint8_t v[20];
        char hex[41];
        for (unsigned b = 0; b < 20u; b++) v[b] = (uint8_t)(0x40u + i * 7u + b);
        fuzz_hex_encode(v, sizeof(v), hex);
        n += snprintf(json + n, sizeof(json) - (size_t)n, ",\"%s\":\"%s\"", names20[i], hex);
        assert((size_t)n < sizeof(json));
    }
    for (size_t i = 0; i < sizeof(names21) / sizeof(names21[0]); i++) {
        uint8_t v[21];
        char hex[43];
        v[0] = 0u;
        for (unsigned b = 1; b < 21u; b++) v[b] = (uint8_t)(0xF0u - i - b);
        fuzz_hex_encode(v, sizeof(v), hex);
        n += snprintf(json + n, sizeof(json) - (size_t)n, ",\"%s\":\"%s\"", names21[i], hex);
        assert((size_t)n < sizeof(json));
    }
    n += snprintf(json + n, sizeof(json) - (size_t)n, "}}");
    assert((size_t)n < sizeof(json));

    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, (size_t)n, err, sizeof(err)) == NK_PSP_OK);

    enum { SIZE = 0x90u + 0x80u };
    uint8_t in[SIZE], out[SIZE];
    memset(in, 0, sizeof(in));
    put32le(in + 0x60, 1u);      /* KIRK_MODE_CMD1 */
    in[0x64] = 1u;               /* ecdsa_hash: signed with the curve-1 key */
    put32le(in + 0x70, 0x80u);   /* data_size */
    put32le(in + 0x74, 0x10u);   /* data_offset */
    for (unsigned i = 0; i < 0x80u; i++) in[0x90u + i] = (uint8_t)i;

    NkPspCtx ctx;
    nk_psp_ctx_init(&ctx, ks);
    int rc = sceUtilsBufferCopyWithRange(&ctx, out, SIZE, in, SIZE, KIRK_CMD_DECRYPT_PRIVATE);
    assert(rc != KIRK_INVALID_OPERATION);   /* the curve and public key loaded */
    assert(rc != KIRK_OPERATION_SUCCESS);   /* a fake signature never verifies */
    assert(ctx.missing_entry[0] == '\0');
    nk_keystore_free(ks);
}

/* nk_ec_mod_n finishes in a fixed number of steps for every order a key file
 * can supply (the earlier repeated subtraction hung on a tiny order), and it
 * agrees with the definition for orders near the real 160-bit ones. */
static void test_ec_mod_n_is_bounded(unsigned iters) {
    printf("[FUZZ] Testing bounded reduction modulo a key-file curve order (%u iterations)...\n",
           iters);
    fflush(stdout);
    uint8_t x[NK_EC_BYTES], nn[NK_EC_BYTES], out[NK_EC_BYTES];
    memset(x, 0xFF, sizeof(x));
    memset(nn, 0, sizeof(nn));
    assert(nk_ec_mod_n(x, nn, out) == -1);             /* order 0 is refused */
    nn[NK_EC_BYTES - 1] = 2u;
    assert(nk_ec_mod_n(x, nn, out) == 0);              /* (2^160 - 1) mod 2 = 1 */
    for (unsigned i = 0; i + 1u < NK_EC_BYTES; i++) assert(out[i] == 0u);
    assert(out[NK_EC_BYTES - 1] == 1u);
    nn[NK_EC_BYTES - 1] = 3u;
    assert(nk_ec_mod_n(x, nn, out) == 0);              /* 2^160 = 1 (mod 3) */
    for (unsigned i = 0; i < NK_EC_BYTES; i++) assert(out[i] == 0u);
    memset(nn, 0xFF, sizeof(nn));
    assert(nk_ec_mod_n(x, nn, out) == 0);              /* x == n */
    for (unsigned i = 0; i < NK_EC_BYTES; i++) assert(out[i] == 0u);

    /* Orders with the top bit set: x mod n is x or x - n (one subtraction). */
    for (unsigned it = 0; it < iters; it++) {
        for (unsigned i = 0; i < NK_EC_BYTES; i++) {
            x[i] = (uint8_t)fuzz_rand32();
            nn[i] = (uint8_t)fuzz_rand32();
        }
        nn[0] |= 0x80u;
        uint8_t expect[NK_EC_BYTES];
        int x_ge_n = memcmp(x, nn, NK_EC_BYTES) >= 0;
        int borrow = 0;
        for (int i = NK_EC_BYTES - 1; i >= 0; i--) {
            int d = (int)x[i] - (x_ge_n ? (int)nn[i] : 0) - borrow;
            borrow = d < 0;
            expect[i] = (uint8_t)(d < 0 ? d + 256 : d);
        }
        assert(nk_ec_mod_n(x, nn, out) == 0);
        assert(memcmp(out, expect, NK_EC_BYTES) == 0);
    }
}

static void test_fuzz_kirk(unsigned iters) {
    printf("[FUZZ] Testing KIRK command dispatch on hostile headers "
           "(%u iterations)...\n", iters);
    fflush(stdout);

    char json[1024];
    size_t json_len = build_keystore_json(json, sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, json_len, err, sizeof(err)) == NK_PSP_OK);

    /* Two synthetic header shapes the attacker controls: a CMD1 block
     * (0x90 header: mode, ecdsa_hash, data_size, data_offset) and an
     * AES128-CBC block (0x14 header: mode, keyseed, data_size), each
     * followed by a 0x80 body. */
    enum { FUZZ_KIRK_SIZE = 0x90u + 0x80u, FUZZ_KIRK_GUARD = 64 };
    uint8_t cmd1_seed[FUZZ_KIRK_SIZE];
    uint8_t cbc_seed[FUZZ_KIRK_SIZE];
    memset(cmd1_seed, 0, sizeof(cmd1_seed));
    memcpy(cmd1_seed, "CMAC", 4);       /* AES_key slot */
    put32le(cmd1_seed + 0x60, 1u);      /* KIRK_MODE_CMD1 */
    cmd1_seed[0x64] = 0u;               /* ecdsa_hash */
    put32le(cmd1_seed + 0x70, 0x80u);   /* data_size */
    put32le(cmd1_seed + 0x74, 0x10u);   /* data_offset */
    memset(cbc_seed, 0, sizeof(cbc_seed));
    put32le(cbc_seed, 4u);              /* KIRK_MODE_ENCRYPT_CBC */
    put32le(cbc_seed + 0x0C, FUZZ_PSP_CODE); /* keyvault slot */
    put32le(cbc_seed + 0x10, 0x80u);    /* data_size (16-byte aligned) */
    for (unsigned i = 0; i < 0x80u; i++) {
        cmd1_seed[0x90u + i] = (uint8_t)(i * 3u);
        cbc_seed[0x90u + i] = (uint8_t)(i * 5u);
    }

    static const int kirk_commands[] = {
        KIRK_CMD_DECRYPT_PRIVATE, KIRK_CMD_ENCRYPT_IV_0, KIRK_CMD_DECRYPT_IV_0,
        KIRK_CMD_PRIV_SIGN_CHECK, KIRK_CMD_SHA1_HASH, 0x7F};

    /* The unmutated CBC header is a well-formed command: the AES pass runs
     * and writes exactly data_size bytes at 0x14, and nothing past the
     * caller's declared output size. */
    {
        uint8_t *outbuf = (uint8_t *)malloc(FUZZ_KIRK_SIZE + FUZZ_KIRK_GUARD);
        assert(outbuf != NULL);
        memset(outbuf, FUZZ_CANARY, FUZZ_KIRK_SIZE + FUZZ_KIRK_GUARD);
        NkPspCtx ctx;
        nk_psp_ctx_init(&ctx, ks);
        assert(sceUtilsBufferCopyWithRange(&ctx, outbuf, FUZZ_KIRK_SIZE, cbc_seed,
                                           FUZZ_KIRK_SIZE,
                                           KIRK_CMD_ENCRYPT_IV_0) ==
               KIRK_OPERATION_SUCCESS);
        assert(outbuf[0x14] != FUZZ_CANARY);
        for (unsigned g = 0; g < FUZZ_KIRK_GUARD; g++) {
            assert(outbuf[FUZZ_KIRK_SIZE + g] == FUZZ_CANARY);
        }
        free(outbuf);
    }

    unsigned accepted = 0;
    for (unsigned i = 0; i < iters; i++) {
        int cmd = kirk_commands[fuzz_rand32() % 6u];
        const uint8_t *seed = ((fuzz_rand32() % 2u) != 0u) ? cmd1_seed : cbc_seed;
        size_t insize = FUZZ_KIRK_SIZE;
        size_t scratch;
        uint8_t work[FUZZ_KIRK_SIZE];
        memcpy(work, seed, insize);
        scratch = insize;
        mutate_buffer(work, &scratch, insize);
        /* The command gets the mutated length and a copy that ends there, so
         * a read past the length it was given leaves the allocation. */
        uint8_t *inbuf = fuzz_exact_copy(work, scratch);

        /* Exactly the caller's declared output size, plus a poisoned tail:
         * any write past the negotiated size is caught without a sanitizer. */
        uint8_t *outbuf = (uint8_t *)malloc(insize + FUZZ_KIRK_GUARD);
        assert(outbuf != NULL);
        memset(outbuf, FUZZ_CANARY, insize + FUZZ_KIRK_GUARD);
        NkPspCtx ctx;
        nk_psp_ctx_init(&ctx, ks);
        int rc = sceUtilsBufferCopyWithRange(&ctx, outbuf, (int)insize, inbuf,
                                             (int)scratch, cmd);
        for (unsigned g = 0; g < FUZZ_KIRK_GUARD; g++) {
            assert(outbuf[insize + g] == FUZZ_CANARY);
        }
        if (rc == KIRK_OPERATION_SUCCESS) accepted++;
        free(outbuf);
        free(inbuf);

        /* The ECDSA commands take fixed, exactly-checked sizes. */
        if ((i % 4u) == 0u) {
            uint8_t cmd13_out[0x28];
            uint8_t *heap13 = (uint8_t *)malloc(0x3Cu);
            uint8_t *heap17 = (uint8_t *)malloc(0x64u);
            assert(heap13 != NULL && heap17 != NULL);
            memset(heap13, 0x11u, 0x3Cu);
            memset(heap17, 0x22u, 0x64u);
            scratch = 0x3Cu;
            mutate_buffer(heap13, &scratch, 0x3Cu);
            scratch = 0x64u;
            mutate_buffer(heap17, &scratch, 0x64u);
            memset(cmd13_out, 0, sizeof(cmd13_out));
            nk_psp_ctx_init(&ctx, ks);
            (void)sceUtilsBufferCopyWithRange(&ctx, cmd13_out,
                                              (int)sizeof(cmd13_out), heap13,
                                              (int)0x3Cu,
                                              KIRK_CMD_ECDSA_MULTIPLY_POINT);
            nk_psp_ctx_init(&ctx, ks);
            (void)sceUtilsBufferCopyWithRange(&ctx, NULL, 0, heap17,
                                              (int)0x64u,
                                              KIRK_CMD_ECDSA_VERIFY);
            nk_psp_ctx_init(&ctx, ks);
            (void)sceUtilsBufferCopyWithRange(&ctx, NULL, 0, heap17,
                                              (int)0x64u - 1,
                                              KIRK_CMD_ECDSA_VERIFY);
            free(heap13);
            free(heap17);
        }
    }
    nk_keystore_free(ks);
    printf("[FUZZ] KIRK dispatch completed: %u/%u accepted, 0 crashes\n",
           accepted, iters);
    fflush(stdout);
}

/* A KIRK pass of zero bytes is refused and touches neither buffer. The CBC
 * decrypt handled its first block before checking the length, so kirk7 with
 * size 0 (a multiple of 16) read and wrote 16 bytes past both buffers. */
static void test_kirk_pass_of_zero_bytes_is_refused(void) {
    printf("[KIRK] Testing that an empty KIRK pass is refused...\n");
    fflush(stdout);
    char json[1024];
    size_t json_len = build_keystore_json(json, sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, json_len, err, sizeof(err)) == NK_PSP_OK);
    uint8_t in[16], out[16];
    memset(in, 0x5A, sizeof(in));
    memset(out, FUZZ_CANARY, sizeof(out));
    NkPspCtx ctx;
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk7(&ctx, out, in, 0, FUZZ_PSP_CODE) != KIRK_OPERATION_SUCCESS);
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk4(&ctx, out, in, 0, FUZZ_PSP_CODE) != KIRK_OPERATION_SUCCESS);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    /* A one-block pass still runs. */
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk7(&ctx, out, in, 16, FUZZ_PSP_CODE) == KIRK_OPERATION_SUCCESS);
    nk_keystore_free(ks);
    printf("[KIRK] Empty KIRK passes refused\n");
    fflush(stdout);
}

/* A CMD1 block of data_size bytes (a multiple of 16, at data_offset 0x10)
 * sealed under cmd1_key the way kirk_CMD10 checks it: the header keys are
 * CBC-wrapped under cmd1_key, the body CBC-encrypted under the AES key, and
 * both CMACs taken under the CMAC key. Synthetic keys and bytes only. */
enum { KIRK_TEST_DATA = 0x40u, KIRK_TEST_CMD1_SIZE = 0x90u + 0x10u + 0x40u };
static void build_kirk_cmd1(uint8_t in[KIRK_TEST_CMD1_SIZE], const uint8_t cmd1_key[16],
                            const uint8_t plain[KIRK_TEST_DATA]) {
    uint8_t keys[32];
    AES_ctx k;
    memset(in, 0, KIRK_TEST_CMD1_SIZE);
    fuzz_fake_key(keys, 7u);
    fuzz_fake_key(keys + 16, 8u);
    put32le(in + 0x60, 1u);               /* KIRK_MODE_CMD1 */
    put32le(in + 0x70, KIRK_TEST_DATA);   /* data_size */
    put32le(in + 0x74, 0x10u);            /* data_offset */
    AES_set_key(&k, keys, 128);
    AES_cbc_encrypt(&k, plain, in + 0x90 + 0x10, (int)KIRK_TEST_DATA);
    AES_set_key(&k, keys + 16, 128);
    AES_CMAC(&k, in + 0x60, 0x30, in + 0x20);
    AES_CMAC(&k, in + 0x60, 0x30 + 0x10 + (int)KIRK_TEST_DATA, in + 0x30);
    AES_set_key(&k, cmd1_key, 128);
    AES_cbc_encrypt(&k, keys, in, 32);
}

static NkKeystore *kirk_test_keystore(int with_cmd1, unsigned cmd1_id) {
    uint8_t cmd1[16], vault[16];
    char cmd1_hex[33], vault_hex[33], json[512];
    fuzz_fake_key(cmd1, cmd1_id);
    fuzz_fake_key(vault, 2u);
    fuzz_hex_encode(cmd1, sizeof(cmd1), cmd1_hex);
    fuzz_hex_encode(vault, sizeof(vault), vault_hex);
    int n = with_cmd1
        ? snprintf(json, sizeof(json),
                   "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{"
                   "\"kirk.cmd1.key\":\"%s\",\"kirk.keyvault.%d\":\"%s\"}}",
                   cmd1_hex, FUZZ_PSP_CODE, vault_hex)
        : snprintf(json, sizeof(json),
                   "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{"
                   "\"kirk.keyvault.%d\":\"%s\"}}", FUZZ_PSP_CODE, vault_hex);
    assert(n > 0 && (size_t)n < sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, (size_t)n, err, sizeof(err)) == NK_PSP_OK);
    return ks;
}

/* The CMD1 wrapping key is the one in the KeyStore of the context passed to
 * the command. It used to live in one process-wide AES schedule that
 * kirk_init rewrote, so a block sealed under key store A failed once key
 * store B had been initialised, and a context with no CMD1 key decrypted
 * with whichever key was initialised last. */
static void test_kirk_cmd1_key_comes_from_the_callers_ctx(void) {
    printf("[KIRK] Testing that CMD1 uses the caller's key store...\n");
    fflush(stdout);
    uint8_t cmd1_a[16], plain[KIRK_TEST_DATA], in[KIRK_TEST_CMD1_SIZE], out[KIRK_TEST_CMD1_SIZE];
    fuzz_fake_key(cmd1_a, 1u);
    for (unsigned i = 0; i < KIRK_TEST_DATA; i++) plain[i] = (uint8_t)(0xA0u ^ (i * 11u));
    build_kirk_cmd1(in, cmd1_a, plain);
    NkKeystore *ks_a = kirk_test_keystore(1, 1u);
    NkKeystore *ks_b = kirk_test_keystore(1, 9u);
    NkKeystore *ks_none = kirk_test_keystore(0, 0u);
    NkPspCtx ctx_a, ctx_b, ctx_none;

    nk_psp_ctx_init(&ctx_a, ks_a);
    nk_psp_ctx_init(&ctx_b, ks_b);
    assert(kirk_init(&ctx_a) == KIRK_OPERATION_SUCCESS);
    assert(kirk_init(&ctx_b) == KIRK_OPERATION_SUCCESS);
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx_a, ks_a);
    assert(sceUtilsBufferCopyWithRange(&ctx_a, out, (int)sizeof(out), in, (int)sizeof(in),
                                       KIRK_CMD_DECRYPT_PRIVATE) == KIRK_OPERATION_SUCCESS);
    assert(memcmp(out, plain, sizeof(plain)) == 0);
    nk_psp_ctx_init(&ctx_b, ks_b);
    assert(sceUtilsBufferCopyWithRange(&ctx_b, out, (int)sizeof(out), in, (int)sizeof(in),
                                       KIRK_CMD_DECRYPT_PRIVATE) != KIRK_OPERATION_SUCCESS);

    nk_psp_ctx_init(&ctx_a, ks_a);
    assert(kirk_init(&ctx_a) == KIRK_OPERATION_SUCCESS);
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx_none, ks_none);
    assert(sceUtilsBufferCopyWithRange(&ctx_none, out, (int)sizeof(out), in, (int)sizeof(in),
                                       KIRK_CMD_DECRYPT_PRIVATE) != KIRK_OPERATION_SUCCESS);
    assert(strcmp(ctx_none.missing_entry, "kirk.cmd1.key") == 0);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    nk_psp_ctx_init(&ctx_none, ks_none);
    assert(sceUtilsBufferCopyWithRange(&ctx_none, NULL, 0, in, (int)sizeof(in),
                                       KIRK_CMD_PRIV_SIGN_CHECK) != KIRK_OPERATION_SUCCESS);
    assert(strcmp(ctx_none.missing_entry, "kirk.cmd1.key") == 0);

    nk_keystore_free(ks_a);
    nk_keystore_free(ks_b);
    nk_keystore_free(ks_none);
    printf("[KIRK] CMD1 keys follow the caller's key store\n");
    fflush(stdout);
}

/* Every KIRK command that writes output refuses an output size smaller than
 * what it would write, and writes nothing. The dispatcher used to drop
 * outsize for CMD1, CMD4, CMD7 and CMD11, which wrote data_size (or the
 * 20-byte digest) whatever the caller's buffer held. */
static void test_kirk_commands_respect_outsize(void) {
    printf("[KIRK] Testing that KIRK commands respect the output size...\n");
    fflush(stdout);
    enum { GUARD = 64 };
    uint8_t cmd1_a[16], plain[KIRK_TEST_DATA], in[KIRK_TEST_CMD1_SIZE];
    uint8_t out[KIRK_TEST_CMD1_SIZE + GUARD];
    fuzz_fake_key(cmd1_a, 1u);
    for (unsigned i = 0; i < KIRK_TEST_DATA; i++) plain[i] = (uint8_t)(i * 5u + 1u);
    build_kirk_cmd1(in, cmd1_a, plain);
    NkKeystore *ks = kirk_test_keystore(1, 1u);
    NkPspCtx ctx;
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk_init(&ctx) == KIRK_OPERATION_SUCCESS);

    /* CMD1 writes data_size (0x40) bytes. */
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)KIRK_TEST_DATA - 16, in, (int)sizeof(in),
                                       KIRK_CMD_DECRYPT_PRIVATE) == KIRK_INVALID_SIZE);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)KIRK_TEST_DATA, in, (int)sizeof(in),
                                       KIRK_CMD_DECRYPT_PRIVATE) == KIRK_OPERATION_SUCCESS);
    assert(memcmp(out, plain, sizeof(plain)) == 0);
    for (size_t i = KIRK_TEST_DATA; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);

    /* CMD7 writes data_size bytes at 0; CMD4 writes them after the 0x14 header. */
    uint8_t cbc[0x14 + KIRK_TEST_DATA];
    memset(cbc, 0x3C, sizeof(cbc));
    put32le(cbc, 5u);                      /* KIRK_MODE_DECRYPT_CBC */
    put32le(cbc + 0x0C, FUZZ_PSP_CODE);    /* keyvault slot */
    put32le(cbc + 0x10, KIRK_TEST_DATA);   /* data_size */
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)KIRK_TEST_DATA - 16, cbc, (int)sizeof(cbc),
                                       KIRK_CMD_DECRYPT_IV_0) == KIRK_INVALID_SIZE);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)KIRK_TEST_DATA, cbc, (int)sizeof(cbc),
                                       KIRK_CMD_DECRYPT_IV_0) == KIRK_OPERATION_SUCCESS);
    for (size_t i = KIRK_TEST_DATA; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);

    put32le(cbc, 4u);                      /* KIRK_MODE_ENCRYPT_CBC */
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)sizeof(cbc) - 16, cbc, (int)sizeof(cbc),
                                       KIRK_CMD_ENCRYPT_IV_0) == KIRK_INVALID_SIZE);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, (int)sizeof(cbc), cbc, (int)sizeof(cbc),
                                       KIRK_CMD_ENCRYPT_IV_0) == KIRK_OPERATION_SUCCESS);
    for (size_t i = sizeof(cbc); i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);

    /* CMD11 writes a 20-byte SHA-1 digest. */
    uint8_t sha_in[4 + 8];
    memset(sha_in, 0x61, sizeof(sha_in));
    put32le(sha_in, 8u);
    memset(out, FUZZ_CANARY, sizeof(out));
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, 19, sha_in, (int)sizeof(sha_in),
                                       KIRK_CMD_SHA1_HASH) == KIRK_INVALID_SIZE);
    for (size_t i = 0; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);
    nk_psp_ctx_init(&ctx, ks);
    assert(sceUtilsBufferCopyWithRange(&ctx, out, 20, sha_in, (int)sizeof(sha_in),
                                       KIRK_CMD_SHA1_HASH) == KIRK_OPERATION_SUCCESS);
    for (size_t i = 20; i < sizeof(out); i++) assert(out[i] == FUZZ_CANARY);

    nk_keystore_free(ks);
    printf("[KIRK] KIRK commands respect the output size\n");
    fflush(stdout);
}

/* CMD10 refuses an input shorter than its 0x90-byte header before it reads
 * any header field. It used to read the mode at 0x60 and data_size at 0x70
 * first, so a short input was judged by bytes past its declared size: here a
 * mode of 0 there gave KIRK_INVALID_MODE, and an exact-size copy is a heap
 * over-read under a sanitizer. */
static void test_kirk_cmd10_short_input_is_refused(void) {
    printf("[KIRK] Testing that CMD10 refuses an input shorter than its header...\n");
    fflush(stdout);
    static const int short_sizes[] = {0, 1, 0x60, 0x64, 0x74, 0x8F};
    uint8_t block[0x90];
    memset(block, 0, sizeof(block)); /* mode 0 at 0x60, data_size 0 at 0x70 */
    NkKeystore *ks = kirk_test_keystore(1, 1u);
    NkPspCtx ctx;
    for (size_t i = 0; i < sizeof(short_sizes) / sizeof(short_sizes[0]); i++) {
        const int n = short_sizes[i];
        nk_psp_ctx_init(&ctx, ks);
        assert(kirk_CMD10(&ctx, block, n) == KIRK_INVALID_SIZE);
        uint8_t *exact = fuzz_exact_copy(block, (size_t)n);
        nk_psp_ctx_init(&ctx, ks);
        assert(sceUtilsBufferCopyWithRange(&ctx, NULL, 0, exact, n,
                                           KIRK_CMD_PRIV_SIGN_CHECK) == KIRK_INVALID_SIZE);
        free(exact);
    }
    /* A negative size is refused the same way. */
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk_CMD10(&ctx, block, -1) == KIRK_INVALID_SIZE);
    /* The full header with mode 0 is still judged by its mode. */
    nk_psp_ctx_init(&ctx, ks);
    assert(kirk_CMD10(&ctx, block, (int)sizeof(block)) == KIRK_INVALID_MODE);
    nk_keystore_free(ks);
    printf("[KIRK] CMD10 refuses short inputs\n");
    fflush(stdout);
}

/* ---- KL4E / KL3E decoder ---------------------------------------------- */

static void test_fuzz_kle(unsigned iters) {
    printf("[FUZZ] Testing KL4E/KL3E decoder on hostile headers "
           "(%u iterations)...\n", iters);
    fflush(stdout);

    uint8_t payload[64];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i * 5u + 9u);

    /* A synthetic "uncompressed" KL stream: the firmware's direct-copy
     * form, which is the one form a host can produce without the range
     * encoder.  Here the arithmetic-coded form is reached only by mutating
     * it; tools/test_psp_decrypt.py has the encoder and its known answers. */
    uint8_t kl4e[128];
    size_t kl4e_len = 0;
    memcpy(kl4e, "KL4E", 4);
    kl4e[4] = 0x80u | 3u; /* direct copy, shift = 3 */
    put32be(kl4e + 5, (uint32_t)sizeof(payload));
    memcpy(kl4e + 9, payload, sizeof(payload));
    kl4e_len = 9u + sizeof(payload);
    uint8_t kl3e[128];
    memcpy(kl3e, "KL3E", 4);
    memcpy(kl3e + 4, kl4e + 4, kl4e_len - 4u);
    size_t kl3e_len = kl4e_len;

    uint8_t *out = (uint8_t *)malloc(FUZZ_KLE_SIZE);
    assert(out != NULL);
    memset(out, 0, FUZZ_KLE_SIZE);
    {
        void *end = NULL;
        int rc = decompress_kle(out, (int)FUZZ_KLE_SIZE, kl4e + 4,
                                (int)(kl4e_len - 4u), &end, 1);
        assert(rc == (int)sizeof(payload));
        assert(memcmp(out, payload, sizeof(payload)) == 0);
        assert(end != NULL);
        assert((uint8_t *)end >= kl4e + 4 && (uint8_t *)end <= kl4e + kl4e_len);
    }
    /* A stream that declares more bytes than it carries fails closed
     * instead of copying from beyond the input. */
    {
        uint8_t truncated[12];
        void *end = NULL;
        int rc;
        memcpy(truncated, kl4e, sizeof(truncated));
        put32be(truncated + 5, 0x400u); /* claims 1024 bytes, carries 7 */
        rc = decompress_kle(out, (int)FUZZ_KLE_SIZE, truncated + 4,
                            (int)(sizeof(truncated) - 4u), &end, 1);
        assert(rc < 0);
        assert(end == NULL);
    }
    /* Fewer than the five header bytes is refused outright. */
    {
        void *end = NULL;
        assert(decompress_kle(out, (int)FUZZ_KLE_SIZE, kl4e + 4, 4, &end, 1) < 0);
        assert(decompress_kle(out, (int)FUZZ_KLE_SIZE, kl4e + 4, 0, &end, 0) < 0);
    }

    unsigned decoded = 0;
    for (unsigned i = 0; i < iters; i++) {
        int is_kl4e = (fuzz_rand32() % 2u) != 0u;
        const uint8_t *seed = is_kl4e ? kl4e : kl3e;
        size_t seed_len = is_kl4e ? kl4e_len : kl3e_len;
        uint8_t work[128];
        assert(seed_len <= sizeof(work));
        memcpy(work, seed, seed_len);
        size_t cur_size = seed_len;
        mutate_buffer(work, &cur_size, seed_len);
        /* A truncation shrinks cur_size below seed_len: the decoder gets an exact copy. */
        uint8_t *inbuf = fuzz_exact_copy(work, cur_size);

        memset(out, 0, FUZZ_KLE_SIZE);
        void *end = NULL;
        int in_size = (cur_size > 4u) ? (int)(cur_size - 4u) : 0;
        int rc = decompress_kle(out, (int)FUZZ_KLE_SIZE, in_size > 0 ? inbuf + 4 : inbuf, in_size,
                                &end, is_kl4e);
        assert(rc <= (int)FUZZ_KLE_SIZE);
        if (rc > 0) {
            assert((uint8_t *)end >= inbuf && (uint8_t *)end <= inbuf + cur_size);
            decoded++;
        }
        free(inbuf);
    }
    free(out);
    printf("[FUZZ] KL4E/KL3E completed: %u/%u decoded, 0 crashes\n", decoded, iters);
    fflush(stdout);
}

/* The arithmetic-coded form picks its probability contexts from the output
 * position. The decoder took those bits from the host address of the output
 * cursor (and of a stack table), so the same stream decoded into a buffer at
 * another alignment gave other bytes or another result. Every stream here
 * decodes identically, result and bytes, at each offset from 1 to 7 bytes past
 * an aligned buffer. Shift 7 makes the literal context read the output
 * position; the streams are deterministic pseudo-random bytes, decoded until
 * they end or fail, which the original decoder told apart by alignment in
 * about one case in sixteen. */
static void test_kle_decoding_ignores_host_alignment(void) {
    printf("[KLE] Testing that KL4E/KL3E output does not depend on buffer alignment...\n");
    fflush(stdout);
    enum { KLE_OUT = 0x800u, KLE_IN = 0x400u, KLE_STREAMS = 256u };
    uint8_t *base = (uint8_t *)malloc(KLE_OUT + 32u);
    uint8_t *reference = (uint8_t *)malloc(KLE_OUT);
    uint8_t in[KLE_IN];
    assert(base != NULL && reference != NULL);
    uint8_t *aligned = base + (16u - ((uintptr_t)base & 15u)) % 16u;
    size_t produced = 0;
    for (unsigned stream = 0; stream < KLE_STREAMS; stream++) {
        uint32_t state = 0x9E3779B9u * (stream + 1u);
        for (unsigned i = 0; i < KLE_IN; i++) {
            state = state * 1664525u + 1013904223u;
            in[i] = (uint8_t)(state >> 24);
        }
        in[0] = (uint8_t)(0x07u | ((stream & 3u) << 3)); /* coded form, shift 7 */
        int is_kl4e = (int)(stream & 1u);
        memset(aligned, 0, KLE_OUT);
        int rc0 = decompress_kle(aligned, (int)KLE_OUT, in, (int)KLE_IN, NULL, is_kl4e);
        memcpy(reference, aligned, KLE_OUT);
        for (size_t i = 0; i < KLE_OUT; i++) produced += reference[i] != 0;
        for (unsigned offset = 1; offset < 8u; offset++) {
            uint8_t *shifted = aligned + offset;
            memset(shifted, 0, KLE_OUT);
            int rc = decompress_kle(shifted, (int)KLE_OUT, in, (int)KLE_IN, NULL, is_kl4e);
            assert(rc == rc0);
            assert(memcmp(shifted, reference, KLE_OUT) == 0);
        }
    }
    /* The streams decoded real output, so the contexts were exercised. */
    assert(produced >= 1024u);
    free(reference);
    free(base);
    printf("[KLE] %u streams (%zu output bytes) decode identically at every alignment\n",
           (unsigned)KLE_STREAMS, produced);
    fflush(stdout);
}


static void test_ec_verify(void) {
    printf("[EC] Testing ECDSA verification nk_ec_verify...\n");
    fflush(stdout);

    static const NkEcParams params = {
        .p  = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xec, 0x3f},
        .a  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
        .b  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07},
        .n  = {0x00, 0x00, 0x00, 0x02, 0xdd, 0xda, 0x86, 0xe6, 0x06, 0x34, 0x61, 0x23, 0x57, 0xb2, 0x70, 0xf2, 0x39, 0xc7, 0xaa, 0x0d},
        .gx = {0x35, 0x31, 0x75, 0xc3, 0x7a, 0x8e, 0xb7, 0x50, 0x18, 0xde, 0x71, 0x39, 0x46, 0xa3, 0xb5, 0x14, 0x86, 0x5e, 0x6d, 0x06},
        .gy = {0xd0, 0x5f, 0x61, 0xeb, 0x24, 0x09, 0xd5, 0x02, 0xc6, 0x7e, 0xbe, 0xca, 0xa9, 0xf6, 0xe8, 0x3b, 0x2b, 0x51, 0x70, 0x46}
    };

    static const uint8_t qx[20] = {0x4c, 0x89, 0x5d, 0x17, 0x81, 0x3d, 0x5a, 0xd0, 0xe4, 0xcb, 0xc9, 0x98, 0x2c, 0xce, 0x7d, 0x4e, 0xe6, 0x7c, 0x43, 0x45};
    static const uint8_t qy[20] = {0xaf, 0x33, 0x45, 0x4c, 0x21, 0x7a, 0x87, 0x99, 0xcb, 0x6c, 0x61, 0x1b, 0x23, 0x13, 0xed, 0xbe, 0x4c, 0xb9, 0xff, 0x46};
    static const uint8_t hash[20] = {0x00, 0x00, 0x00, 0x00, 0xde, 0xad, 0xbe, 0xef, 0xca, 0xfe, 0xba, 0xbe, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};
    static const uint8_t r[20] = {0x00, 0x00, 0x00, 0x00, 0x7b, 0xd8, 0xa2, 0xa2, 0x41, 0x0e, 0x04, 0x10, 0x34, 0x51, 0xc7, 0x80, 0x77, 0x43, 0x49, 0x4b};
    static const uint8_t s[20] = {0x00, 0x00, 0x00, 0x01, 0x46, 0x76, 0x4d, 0xf3, 0xd4, 0x65, 0xa3, 0x95, 0xc8, 0x19, 0x3c, 0xc3, 0xfb, 0x28, 0xdd, 0x3d};

    /* 1. KAT happy path: valid signature must verify (returns 0) */
    assert(nk_ec_verify(&params, qx, qy, hash, r, s) == 0);

    /* 2. Null argument checks (returns -1) */
    assert(nk_ec_verify(NULL, qx, qy, hash, r, s) == -1);
    assert(nk_ec_verify(&params, NULL, qy, hash, r, s) == -1);
    assert(nk_ec_verify(&params, qx, NULL, hash, r, s) == -1);
    assert(nk_ec_verify(&params, qx, qy, NULL, r, s) == -1);
    assert(nk_ec_verify(&params, qx, qy, hash, NULL, s) == -1);
    assert(nk_ec_verify(&params, qx, qy, hash, r, NULL) == -1);

    /* 3. Range checks on r and s */
    uint8_t zero_val[20] = {0};
    assert(nk_ec_verify(&params, qx, qy, hash, zero_val, s) == -1); /* r == 0 */
    assert(nk_ec_verify(&params, qx, qy, hash, r, zero_val) == -1); /* s == 0 */

    uint8_t invalid_r[20], invalid_s[20];
    memcpy(invalid_r, params.n, 20); /* r == n */
    assert(nk_ec_verify(&params, qx, qy, hash, invalid_r, s) == -1);

    memcpy(invalid_s, params.n, 20);
    invalid_s[19]++; /* s > n */
    assert(nk_ec_verify(&params, qx, qy, hash, r, invalid_s) == -1);

    /* 4. Off-curve Public Key Q rejection */
    uint8_t bad_qx[20];
    memcpy(bad_qx, qx, 20);
    bad_qx[19] ^= 1;
    assert(nk_ec_verify(&params, bad_qx, qy, hash, r, s) == -1);

    /* 5. Off-curve Generator G rejection */
    NkEcParams bad_params = params;
    bad_params.gx[19] ^= 1;
    assert(nk_ec_verify(&bad_params, qx, qy, hash, r, s) == -1);

    /* 6. Signature / Message hash corruption rejections */
    uint8_t bad_hash[20], bad_r[20], bad_s[20];

    memcpy(bad_hash, hash, 20);
    bad_hash[10] ^= 0x55;
    assert(nk_ec_verify(&params, qx, qy, bad_hash, r, s) == -1);

    memcpy(bad_r, r, 20);
    bad_r[15] ^= 0xAA;
    assert(nk_ec_verify(&params, qx, qy, hash, bad_r, s) == -1);

    memcpy(bad_s, s, 20);
    bad_s[15] ^= 0xFF;
    assert(nk_ec_verify(&params, qx, qy, hash, r, bad_s) == -1);

    /* 7. Point sum resulting in point at infinity:
     * If Q = -G = (gx, p - gy), and hash = 1, r = 1, s = 1 (so u1 = 1, u2 = 1),
     * u1 * G + u2 * Q = 1*G + 1*(-G) = infinity point -> return -1.
     */
    {
        NkEcParams p_inf = params;
        uint8_t gy_neg[20];
        int borrow = 0;
        for (int i = 19; i >= 0; i--) {
            int diff = (int)params.p[i] - (int)params.gy[i] - borrow;
            if (diff < 0) { diff += 256; borrow = 1; } else { borrow = 0; }
            gy_neg[i] = (uint8_t)diff;
        }

        uint8_t one[20] = {0};
        one[19] = 1;

        assert(nk_ec_verify(&p_inf, params.gx, gy_neg, one, one, one) == -1);
    }

    printf("[EC] ECDSA verification nk_ec_verify tests PASSED!\n");
    fflush(stdout);
}

/* out = a + b over 20 big-endian bytes; the caller keeps the sum below 2^160. */
static void ec_test_add20(const uint8_t a[NK_EC_BYTES], const uint8_t b[NK_EC_BYTES],
                          uint8_t out[NK_EC_BYTES]) {
    unsigned carry = 0;
    for (int i = NK_EC_BYTES - 1; i >= 0; i--) {
        unsigned sum = (unsigned)a[i] + (unsigned)b[i] + carry;
        out[i] = (uint8_t)sum;
        carry = sum >> 8;
    }
    assert(carry == 0);
}

/* SEC 1 3.2.2.1: a public point's coordinates lie in [0, p). On a field small
 * enough that y + p still fits 160 bits, (x, y + p) satisfies the curve
 * equation modulo p, but the field arithmetic assumes reduced inputs, so the
 * point is refused instead of multiplied. The curve is synthetic: y^2 = x^3 + 7
 * over the largest prime below 2^158 that is 3 mod 4, with the point x = 6, and
 * the expected 0x1234567 * P worked out independently in affine coordinates. */
static void test_ec_unreduced_coordinates_are_refused(void) {
    printf("[EC] Testing that point coordinates at or above p are refused...\n");
    fflush(stdout);
    NkEcParams params;
    memset(&params, 0, sizeof(params));
    static const uint8_t p[20] = {0x3f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                  0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x2b};
    static const uint8_t px[20] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06};
    static const uint8_t py[20] = {0x36, 0x0a, 0x33, 0xaa, 0x72, 0xbe, 0x29, 0xc2, 0x9f, 0xc0,
                                   0x74, 0xd9, 0x63, 0x56, 0x44, 0x87, 0x6d, 0x7b, 0x14, 0xc1};
    static const uint8_t rx[20] = {0x0f, 0x4d, 0xc9, 0xb9, 0x61, 0x6a, 0x48, 0x60, 0xc3, 0x67,
                                   0xf8, 0x0b, 0x69, 0x15, 0x9d, 0x18, 0x32, 0xbd, 0x9b, 0xd6};
    static const uint8_t ry[20] = {0x3a, 0x6f, 0x99, 0x2f, 0x3e, 0xf5, 0x55, 0x52, 0x7f, 0x25,
                                   0x4b, 0x00, 0x70, 0xfb, 0xef, 0x4e, 0x6c, 0x71, 0x55, 0xdb};
    memcpy(params.p, p, sizeof(p));
    params.b[19] = 7;
    memcpy(params.n, p, sizeof(p)); /* only bounds the scalar here */
    memcpy(params.gx, px, sizeof(px));
    memcpy(params.gy, py, sizeof(py));
    uint8_t k[20] = {0};
    k[16] = 0x01; k[17] = 0x23; k[18] = 0x45; k[19] = 0x67;
    uint8_t outx[20], outy[20];

    /* The reduced point multiplies to the independently computed result. */
    assert(nk_ec_point_mul(&params, k, px, py, outx, outy) == 0);
    assert(memcmp(outx, rx, 20) == 0 && memcmp(outy, ry, 20) == 0);

    /* The same point with y + p or x + p is refused. */
    uint8_t y_plus_p[20], x_plus_p[20];
    ec_test_add20(py, p, y_plus_p);
    ec_test_add20(px, p, x_plus_p);
    assert(nk_ec_point_mul(&params, k, px, y_plus_p, outx, outy) == -1);
    assert(nk_ec_point_mul(&params, k, x_plus_p, py, outx, outy) == -1);
    assert(nk_ec_point_mul(&params, k, px, p, outx, outy) == -1); /* y == p */

    /* Verification refuses an unreduced public point, and an unreduced
     * generator, before any arithmetic. */
    uint8_t one[20] = {0};
    one[19] = 1;
    assert(nk_ec_verify(&params, px, y_plus_p, one, one, one) == -1);
    NkEcParams unreduced_g = params;
    memcpy(unreduced_g.gy, y_plus_p, 20);
    assert(nk_ec_verify(&unreduced_g, px, py, one, one, one) == -1);
    printf("[EC] Unreduced point coordinates refused\n");
    fflush(stdout);
}


/* ---------------------------------------------------------------------------
 * 8. PSN UMD images (NPUMDIMG) and the LZRC decoder (issue #295, phase 2)
 *
 * A synthetic PBP whose DATA.PSAR is an NPUMDIMG image, sealed with constant
 * fake keys through the production DRM BB calls (tests/native/
 * psp_seal_fixture.h), is mutated and run through the PBP identification, the
 * header/table parse and every block read. LZRC gets random streams into a
 * guarded buffer. Ceilings: block size 1..4096 sectors, image <= 4 GiB, the
 * whole table and every block inside the file, LZRC output <= the caller's
 * length.
 * -------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *data;
    size_t size;
} FuzzMemSource;

static int fuzz_mem_read_at(void *user, uint64_t offset, void *buf, size_t len) {
    const FuzzMemSource *mem = (const FuzzMemSource *)user;
    if (offset > mem->size || (uint64_t)len > mem->size - offset) return -1;
    memcpy(buf, mem->data + offset, len);
    return 0;
}

static int fuzz_npumdimg_known(int rc) {
    return rc == NK_PSP_OK || rc == NK_PSP_ERR_INPUT || rc == NK_PSP_ERR_FORMAT ||
           rc == NK_PSP_ERR_INTEGRITY || rc == NK_PSP_ERR_UNSUPPORTED ||
           rc == NK_PSP_ERR_DECOMPRESS || rc == NK_PSP_ERR_FIRMWARE ||
           rc == NK_PSP_ERR_PSONE;
}

/* Identify, open and read every block; returns the first failure or OK. */
static int fuzz_npumdimg_walk(NkKeystore *ks, const uint8_t *pbp, size_t size,
                              uint8_t *image, size_t image_cap) {
    FuzzMemSource mem = { pbp, size };
    NkPsarSource src = { fuzz_mem_read_at, &mem, size };
    NkPbpInfo info;
    NkNpumdimg *img = NULL;
    NkPspCtx ctx;
    int rc;
    nk_psp_ctx_init(&ctx, ks);
    rc = nk_pbp_identify(&ctx, &src, &info);
    if (rc != NK_PSP_OK) return rc;
    rc = nk_npumdimg_open(&ctx, &src, &info, &img);
    if (rc != NK_PSP_OK) return rc;
    assert(nk_npumdimg_block_lbas(img) >= 1u &&
           nk_npumdimg_block_lbas(img) <= NK_NPUMDIMG_MAX_BLOCK_LBAS);
    assert(nk_npumdimg_lba_count(img) <= NK_NPUMDIMG_MAX_LBAS);
    for (uint32_t b = 0; b < nk_npumdimg_block_count(img); b++) {
        const uint8_t *data = NULL;
        size_t block_bytes = (size_t)nk_npumdimg_block_lbas(img) * NK_NPUMDIMG_SECTOR;
        rc = nk_npumdimg_read_block(&ctx, img, b, &data);
        if (rc != NK_PSP_OK) break;
        assert(data != NULL);
        if (image != NULL && (size_t)(b + 1u) * block_bytes <= image_cap) {
            memcpy(image + (size_t)b * block_bytes, data, block_bytes);
        }
    }
    nk_npumdimg_close(img);
    return rc;
}

static void test_fuzz_npumdimg(unsigned iters) {
    enum { SECTORS = 24, GUARD = 64, LZ_CAP = 4096 };
    static const int rows[3] = { 0x38, 0x39, 0x63 };
    static const char *const values[3] = { "amctrl.loc_1CD4", "amctrl.loc_1CE4",
                                            "amctrl.loc_1CF4" };
    printf("[FUZZ] Testing PBP identify, NPUMDIMG image and LZRC decoder "
           "(%u iterations)...\n", iters);
    fflush(stdout);

    char json[2048];
    size_t at = 0;
    at += (size_t)snprintf(json + at, sizeof(json) - at,
                           "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{");
    for (unsigned i = 0; i < 6u; i++) {
        uint8_t fake[16];
        char hex[33];
        fuzz_fake_key(fake, 40u + i);
        fuzz_hex_encode(fake, sizeof(fake), hex);
        if (i < 3u) {
            at += (size_t)snprintf(json + at, sizeof(json) - at, "%s\"kirk.keyvault.%d\":\"%s\"",
                                   i ? "," : "", rows[i], hex);
        } else {
            at += (size_t)snprintf(json + at, sizeof(json) - at, ",\"%s\":\"%s\"",
                                   values[i - 3u], hex);
        }
        assert(at < sizeof(json));
    }
    at += (size_t)snprintf(json + at, sizeof(json) - at, "}}");
    assert(at < sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char kerr[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, at, kerr, sizeof(kerr)) == NK_PSP_OK);

    /* A patterned "disc image": the reader checks layout, not content. */
    static uint8_t iso[SECTORS * 2048];
    for (size_t i = 0; i < sizeof(iso); i++) iso[i] = (uint8_t)(i * 7u + (i >> 11));
    NkPspCtx seal;
    nk_psp_ctx_init(&seal, ks);
    size_t seed_len = 0;
    uint8_t *seed = psp_seal_npumdimg_pbp(&seal, "TEST80901", iso, sizeof(iso), 4u, &seed_len);
    static uint8_t image[SECTORS * 2048];
    memset(image, 0, sizeof(image));
    assert(fuzz_npumdimg_walk(ks, seed, seed_len, image, sizeof(image)) == NK_PSP_OK);
    assert(memcmp(image, iso, sizeof(iso)) == 0);

    /* Known answers: the round trip above seals and opens with the same DRM BB code, so a
     * seed, key-row or MAC defect applied both ways would pass it. These bytes come from the
     * independent Python sealer (tools/test_psp_decrypt.py bb_cipher_type1 and bb_mac_type3)
     * under the same fake keys and layout: the first data block (at 0x1C0, seed 0x1C), the
     * encrypted header region (0x40) and the header MAC (0xC0). */
    {
        static const uint8_t block0_head[32] = {
            0x7Cu, 0x8Bu, 0x47u, 0xC4u, 0xF5u, 0xD3u, 0x70u, 0xCCu, 0x7Au, 0x31u, 0x64u,
            0x79u, 0x7Du, 0x4Fu, 0x1Fu, 0x2Cu, 0xABu, 0x13u, 0x59u, 0x37u, 0x67u, 0xC7u,
            0xB3u, 0xE3u, 0x99u, 0x30u, 0x09u, 0xF3u, 0xC6u, 0x46u, 0x1Fu, 0xEFu };
        static const uint8_t block0_tail[16] = {
            0x90u, 0x1Cu, 0x2Bu, 0xD8u, 0x57u, 0x6Cu, 0x29u, 0x07u, 0x67u, 0xB8u, 0x78u,
            0x6Cu, 0xBFu, 0x10u, 0xF7u, 0x8Eu };
        static const uint8_t header_region[16] = {
            0xA1u, 0x1Eu, 0xEBu, 0x03u, 0x0Du, 0x67u, 0x56u, 0x68u, 0xA5u, 0xA8u, 0x81u,
            0x80u, 0x57u, 0x2Eu, 0x64u, 0x71u };
        static const uint8_t header_mac[16] = {
            0x27u, 0x64u, 0x5Du, 0xAEu, 0xF6u, 0x9Bu, 0x8Au, 0x41u, 0x6Fu, 0x98u, 0x18u,
            0x5Fu, 0x0Au, 0x44u, 0x8Eu, 0xC3u };
        const size_t block_bytes = 4u * 2048u;
        size_t kat_psar = (size_t)seed[0x24] | ((size_t)seed[0x25] << 8) |
                          ((size_t)seed[0x26] << 16) | ((size_t)seed[0x27] << 24);
        assert(kat_psar <= seed_len && seed_len - kat_psar >= 0x1C0u + block_bytes);
        const uint8_t *psar = seed + kat_psar;
        assert(memcmp(psar + 0x1C0u, block0_head, sizeof(block0_head)) == 0);
        assert(memcmp(psar + 0x1C0u + block_bytes - 16u, block0_tail, sizeof(block0_tail)) == 0);
        assert(memcmp(psar + 0x40u, header_region, sizeof(header_region)) == 0);
        assert(memcmp(psar + 0xC0u, header_mac, sizeof(header_mac)) == 0);
    }

    uint8_t *work = (uint8_t *)malloc(seed_len);
    assert(work != NULL);
    size_t psar_at = (size_t)seed[0x24] | ((size_t)seed[0x25] << 8) |
                     ((size_t)seed[0x26] << 16) | ((size_t)seed[0x27] << 24);
    unsigned opened = 0;
    for (unsigned i = 0; i < iters; i++) {
        memcpy(work, seed, seed_len);
        unsigned flips = 1u + fuzz_rand32() % 6u;
        for (unsigned f = 0; f < flips; f++) {
            size_t pos;
            switch (fuzz_rand32() % 4u) {
            case 0: pos = fuzz_rand32() % 0x28u; break;                  /* PBP header */
            case 1: pos = psar_at + fuzz_rand32() % 0x100u; break;       /* image header */
            case 2: pos = psar_at + 0x100u + fuzz_rand32() % 0xC0u; break; /* block table */
            default: pos = fuzz_rand32() % seed_len; break;
            }
            if (pos < seed_len) work[pos] ^= (uint8_t)(1u + fuzz_rand32() % 255u);
        }
        size_t size = (fuzz_rand32() % 8u == 0u) ? fuzz_rand32() % seed_len : seed_len;
        int rc = fuzz_npumdimg_walk(ks, work, size, NULL, 0);
        assert(fuzz_npumdimg_known(rc));
        if (rc == NK_PSP_OK) opened++;
    }
    free(work);
    free(seed);
    nk_keystore_free(ks);

    /* LZRC: random streams never write outside the caller's length. */
    uint8_t *out = (uint8_t *)malloc(LZ_CAP + 2u * GUARD);
    uint8_t in[512];
    unsigned decoded = 0;
    assert(out != NULL);
    for (unsigned i = 0; i < iters; i++) {
        size_t in_len = fuzz_rand32() % sizeof(in);
        size_t out_len = fuzz_rand32() % LZ_CAP;
        for (size_t k = 0; k < in_len; k++) in[k] = (uint8_t)fuzz_rand32();
        if (in_len > 0u && (i & 1u)) in[0] &= 0x7Fu; /* mostly coded streams */
        memset(out, FUZZ_CANARY, LZ_CAP + 2u * GUARD);
        int got = nk_psp_lzrc_decompress(out + GUARD, out_len, in, in_len);
        assert(got <= (int)out_len);
        for (size_t k = 0; k < GUARD; k++) {
            assert(out[k] == FUZZ_CANARY);
            assert(out[GUARD + out_len + k] == FUZZ_CANARY);
        }
        if (got >= 0) decoded++;
    }
    free(out);
    printf("[FUZZ] NPUMDIMG completed: %u/%u mutated packages opened, %u/%u LZRC "
           "streams decoded, 0 crashes\n", opened, iters, decoded, iters);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * Guest arena for the stages whose parsers write guest memory (#969)
 *
 * sr_inrange_n() accepts guest physical [0, 0x0c000000), so the arena covers all of
 * it, exactly as the runtime allocates it: any span a reader validates stays inside
 * the allocation, and a write outside the span it validated is caught by the guard
 * bytes the stage checks, not by luck.
 * -------------------------------------------------------------------------- */
extern uint8_t *g_mem; /* nk_pgf_host.c: NULL unless a stage installs the arena */

#define FUZZ_GUEST_PHYS_BYTES 0x0c000000u
static uint8_t *s_fuzz_guest_arena;

static void fuzz_guest_install(void) {
    s_fuzz_guest_arena = (uint8_t *)calloc(1u, FUZZ_GUEST_PHYS_BYTES);
    assert(s_fuzz_guest_arena);
    g_mem = s_fuzz_guest_arena + 0x08000000u;
}

static void fuzz_guest_remove(void) {
    g_mem = NULL;
    free(s_fuzz_guest_arena);
    s_fuzz_guest_arena = NULL;
}

/* Host byte of a guest address outside the VRAM aperture (RAM and its aliases). */
static uint8_t *fuzz_guest(uint32_t address) {
    return s_fuzz_guest_arena + (address & 0x1FFFFFFFu);
}

/* -----------------------------------------------------------------------------
 * PGF font images (#969)
 *
 * The builder emits a font the reader accepts, with a random shape: revision and
 * header size, a sparse code span, metric tables, indexed and inline metric groups,
 * shadows, a composite glyph and random bitmap nibbles. Each mutation then changes one
 * structural field (a count, a bit width, a record field, a pointer, a section edge),
 * so the reader is driven past its header checks into the glyph walk, and accepted
 * fonts are drawn into guarded guest buffers.
 * -------------------------------------------------------------------------- */
#define FUZZ_PGF_CAP 16384u
#define FUZZ_PGF_MAX_GLYPHS 6u
#define FUZZ_PGF_MAX_SPAN (FUZZ_PGF_MAX_GLYPHS + 4u)
/* The most a glyph needs besides its raster payload: 3 bytes of alignment, a 33-byte
 * record (9 bytes plus three 8-byte metric groups), 6 composite-part bytes and the
 * 6-byte shadow block. The builder keeps this much free for every glyph still to come. */
#define FUZZ_PGF_GLYPH_TAIL 48u
/* The smallest buffer build_fuzz_pgf accepts: the largest header and tables (at most 584
 * bytes) plus a glyph tail for every glyph. */
#define FUZZ_PGF_MIN_CAP 1024u

typedef struct {
    uint32_t first_code;
    uint32_t code_span;
    uint32_t glyph_count;
    uint32_t char_map_bits;
    uint32_t char_pointer_bits;
    size_t char_map_offset;
    size_t char_pointer_offset;
    size_t glyph_data_offset;
    size_t record_offset[FUZZ_PGF_MAX_GLYPHS];
    uint32_t glyph_code[FUZZ_PGF_MAX_GLYPHS];
    size_t section_end[8];
    unsigned section_count;
} FuzzPgfLayout;

static void fuzz_pgf_bits(uint8_t *bytes, size_t byte_count, uint64_t bit_offset,
                          uint32_t bits, uint32_t value) {
    for (uint32_t bit = 0; bit < bits; bit++) {
        uint64_t pos = bit_offset + bit;
        size_t byte = (size_t)(pos / 8u);
        uint8_t mask = (uint8_t)(1u << (pos % 8u));
        if (byte >= byte_count) return;
        if (bit < 32u && ((value >> bit) & 1u) != 0u) bytes[byte] |= mask;
        else bytes[byte] &= (uint8_t)~mask;
    }
}

static size_t fuzz_pgf_packed(uint32_t count, uint32_t bits) {
    return (size_t)((((uint64_t)count * bits) + 31u) / 32u * 4u);
}

/* A metric-table index for a group: an entry of the table, or 255 ("no entry"). */
static uint8_t fuzz_pgf_index(uint8_t count) {
    if (count == 0u || fuzz_rand32() % 8u == 0u) return 0xFFu;
    return (uint8_t)(fuzz_rand32() % count);
}

static size_t build_fuzz_pgf(uint8_t *out, size_t cap, FuzzPgfLayout *layout) {
    assert(cap >= FUZZ_PGF_MIN_CAP);
    memset(out, 0, cap);
    memset(layout, 0, sizeof(*layout));

    unsigned revision_pick = fuzz_rand32() % 8u;
    uint32_t revision = revision_pick < 5u ? 2u : revision_pick == 5u ? 3u :
                        revision_pick == 6u ? 0u : 1u;
    bool long_header = revision == 3u && (fuzz_rand32() & 1u) != 0u;
    uint32_t header_size = long_header ? 412u : 392u;
    uint32_t glyphs = fuzz_pick(1u, FUZZ_PGF_MAX_GLYPHS);
    uint32_t span = glyphs + fuzz_pick(0u, FUZZ_PGF_MAX_SPAN - glyphs);
    /* A third of the fonts start at or just below 'A' so the Latin probe sees them. */
    uint32_t first = fuzz_rand32() % 3u == 0u ? 0x41u - fuzz_pick(0u, 2u) : fuzz_pick(0x20u, 0x3000u);
    uint32_t map_bits = 1u;
    while (((1u << map_bits) - 1u) < glyphs) map_bits++;
    map_bits += fuzz_pick(0u, 3u);
    uint32_t sentinel = (1u << map_bits) - 1u;
    uint32_t pointer_bits = fuzz_pick(13u, 20u);
    uint8_t metric_counts[4];
    for (unsigned t = 0; t < 4u; t++) metric_counts[t] = (uint8_t)fuzz_pick(0u, 4u);
    uint32_t shadow_count = fuzz_pick(0u, 3u);
    uint32_t rev3_counts[2] = { 0u, 0u };
    if (long_header) {
        rev3_counts[0] = fuzz_rand32() & 1u;
        rev3_counts[1] = fuzz_pick(0u, 2u);
    }

    /* Glyph ids land on random code indices; the rest of the span misses (the all-ones
     * sentinel, or a value at or above the glyph count). */
    uint32_t map_values[FUZZ_PGF_MAX_SPAN];
    uint32_t code_of_glyph[FUZZ_PGF_MAX_GLYPHS];
    uint32_t order[FUZZ_PGF_MAX_SPAN];
    for (uint32_t i = 0; i < span; i++) order[i] = i;
    for (uint32_t i = span; i > 1u; i--) {
        uint32_t j = fuzz_rand32() % i;
        uint32_t t = order[i - 1u];
        order[i - 1u] = order[j];
        order[j] = t;
    }
    for (uint32_t i = 0; i < span; i++) {
        map_values[order[i]] = i < glyphs ? i :
            (sentinel > glyphs && (fuzz_rand32() & 1u)) ? fuzz_pick(glyphs, sentinel - 1u) : sentinel;
        if (i < glyphs) code_of_glyph[i] = first + order[i];
    }

    uint8_t *h = out;
    put16le(h + 2u, (uint16_t)header_size);
    memcpy(h + 4u, "PGF0", 4u);
    put32le(h + 8u, revision);
    put32le(h + 0x10u, span);
    put32le(h + 0x14u, glyphs);
    put32le(h + 0x18u, map_bits);
    put32le(h + 0x1cu, pointer_bits);
    h[0x22u] = 4u;
    put32le(h + 0x24u, 640u);
    put32le(h + 0x28u, 1280u);
    put32le(h + 0x2cu, 1920u);
    put32le(h + 0x30u, 3840u);
    memcpy(h + 0x35u, "Fuzz PGF", 8u);
    put16le(h + 0xb6u, (uint16_t)first);
    put16le(h + 0xb8u, (uint16_t)(first + span - 1u));
    for (unsigned field = 0; field < 9u; field++) {
        put32le(h + 0xd4u + field * 4u, fuzz_pick(0u, 1024u));
    }
    put16le(h + 0xfcu, 12u);
    put16le(h + 0xfeu, 13u);
    for (unsigned t = 0; t < 4u; t++) h[0x102u + t] = metric_counts[t];
    put32le(h + 0x16cu, shadow_count);
    put32le(h + 0x170u, shadow_count ? 16u : 0u);
    if (long_header) {
        put32le(h + 0x188u, 7u);
        put16le(h + 0x18cu, (uint16_t)rev3_counts[0]);
        put32le(h + 0x190u, 9u);
        put16le(h + 0x194u, (uint16_t)rev3_counts[1]);
    }

    size_t cursor = header_size;
    layout->section_end[layout->section_count++] = cursor;
    for (unsigned t = 0; t < 4u; t++) {
        for (unsigned e = 0; e < metric_counts[t]; e++) {
            put32le(out + cursor, (uint32_t)((int32_t)fuzz_pick(0u, 2048u) - 1024));
            put32le(out + cursor + 4u, (uint32_t)((int32_t)fuzz_pick(0u, 2048u) - 1024));
            cursor += 8u;
        }
    }
    layout->section_end[layout->section_count++] = cursor;
    for (uint32_t s = 0; s < shadow_count; s++) {
        uint32_t code = fuzz_rand32() % 3u == 0u ? 0u : code_of_glyph[fuzz_rand32() % glyphs];
        put16le(out + cursor + (size_t)s * 2u, (uint16_t)code);
    }
    cursor += fuzz_pgf_packed(shadow_count, shadow_count ? 16u : 0u);
    layout->section_end[layout->section_count++] = cursor;
    if (long_header) {
        size_t bytes = ((size_t)rev3_counts[0] + rev3_counts[1]) * 4u;
        for (size_t b = 0; b < bytes; b++) out[cursor + b] = (uint8_t)fuzz_rand32();
        if (rev3_counts[0] != 0u) {
            /* One (start, length) subcharmap range covering the whole span. */
            put16le(out + cursor, (uint16_t)first);
            put16le(out + cursor + 2u, (uint16_t)span);
        }
        cursor += bytes;
        layout->section_end[layout->section_count++] = cursor;
    }
    layout->char_map_offset = cursor;
    size_t map_length = fuzz_pgf_packed(span, map_bits);
    for (uint32_t i = 0; i < span; i++) {
        fuzz_pgf_bits(out + cursor, map_length, (uint64_t)i * map_bits, map_bits, map_values[i]);
    }
    cursor += map_length;
    layout->section_end[layout->section_count++] = cursor;
    layout->char_pointer_offset = cursor;
    size_t pointer_length = fuzz_pgf_packed(glyphs, pointer_bits);
    cursor += pointer_length;
    layout->section_end[layout->section_count++] = cursor;
    layout->glyph_data_offset = cursor;

    /* Glyph 0 is always a drawable raster, so a composite always has a leaf to name. */
    bool composite_last = glyphs >= 2u && fuzz_rand32() % 3u == 0u;
    for (uint32_t g = 0; g < glyphs; g++) {
        while ((cursor & 3u) != 0u) cursor++;
        size_t record = cursor;
        layout->record_offset[g] = record;
        bool composite = composite_last && g == glyphs - 1u;
        uint32_t row_order = composite ? 3u : (g == 0u ? fuzz_pick(1u, 2u) : fuzz_pick(0u, 2u));
        uint32_t width = fuzz_rand32() % 16u == 0u ? fuzz_pick(1u, 127u) : fuzz_pick(1u, 24u);
        uint32_t height = fuzz_rand32() % 16u == 0u ? fuzz_pick(1u, 127u) : fuzz_pick(1u, 24u);
        if (g != 0u && fuzz_rand32() % 8u == 0u) width = 0u;
        uint32_t flags = fuzz_rand32() & 7u;
        uint32_t shadow_id = shadow_count && (fuzz_rand32() & 1u) ? fuzz_pick(1u, shadow_count) : 0u;
        size_t record_size = 9u;
        for (unsigned group = 0; group < 3u; group++) {
            record_size += (flags & (1u << group)) ? 1u : 8u;
        }
        size_t payload = composite ? 6u : fuzz_pick(0u, (width * height + 1u) / 2u + 8u);
        /* The record, a composite's parts and the shadow block are always written, and
         * every later glyph keeps its own fixed tail; only a raster payload can shrink. */
        size_t fixed = record_size + (composite ? 6u : 0u) + (shadow_id ? 6u : 0u);
        size_t later = (size_t)(glyphs - g - 1u) * FUZZ_PGF_GLYPH_TAIL;
        assert(record + fixed + later <= cap);
        if (!composite && payload > cap - record - fixed - later) {
            payload = cap - record - fixed - later;
        }
        uint32_t shadow_offset = shadow_id ? (uint32_t)(record_size + payload) : 0u;
        size_t bits_size = record_size;
        fuzz_pgf_bits(out + record, bits_size, 0u, 14u, shadow_offset);
        fuzz_pgf_bits(out + record, bits_size, 14u, 7u, width);
        fuzz_pgf_bits(out + record, bits_size, 21u, 7u, height);
        fuzz_pgf_bits(out + record, bits_size, 28u, 7u, fuzz_rand32() & 0x7fu);
        fuzz_pgf_bits(out + record, bits_size, 35u, 7u, fuzz_rand32() & 0x7fu);
        fuzz_pgf_bits(out + record, bits_size, 42u, 2u, row_order);
        fuzz_pgf_bits(out + record, bits_size, 44u, 3u, flags);
        fuzz_pgf_bits(out + record, bits_size, 47u, 1u, 1u);
        fuzz_pgf_bits(out + record, bits_size, 55u, 9u, shadow_id);
        size_t at = record + 8u;
        for (unsigned group = 0; group < 3u; group++) {
            if (flags & (1u << group)) {
                out[at++] = fuzz_pgf_index(metric_counts[group]);
            } else {
                put32le(out + at, (uint32_t)((int32_t)fuzz_pick(0u, 8192u) - 4096));
                put32le(out + at + 4u, (uint32_t)((int32_t)fuzz_pick(0u, 8192u) - 4096));
                at += 8u;
            }
        }
        out[at++] = fuzz_pgf_index(metric_counts[3]);
        assert(at == record + record_size);
        if (composite) {
            unsigned named = fuzz_pick(0u, 2u);
            for (unsigned part = 0; part < 3u; part++) {
                bool name = part == named || (fuzz_rand32() & 1u);
                put16le(out + at + part * 2u, (uint16_t)(name ? code_of_glyph[0] : 0u));
            }
        } else {
            for (size_t b = 0; b < payload; b++) out[at + b] = (uint8_t)fuzz_rand32();
        }
        at += payload;
        if (shadow_id) {
            fuzz_pgf_bits(out + at, 6u, 42u, 2u, fuzz_pick(0u, 2u));
            at += 6u;
        }
        cursor = at;
        fuzz_pgf_bits(out + layout->char_pointer_offset, pointer_length,
                      (uint64_t)g * pointer_bits, pointer_bits,
                      (uint32_t)((record - layout->glyph_data_offset) / 4u));
    }
    layout->section_end[layout->section_count++] = cursor;
    layout->first_code = first;
    layout->code_span = span;
    layout->glyph_count = glyphs;
    layout->char_map_bits = map_bits;
    layout->char_pointer_bits = pointer_bits;
    memcpy(layout->glyph_code, code_of_glyph, sizeof(code_of_glyph[0]) * glyphs);
    assert(cursor <= cap);
    return cursor;
}

/* One structural change: a header field, a glyph record field, a map or pointer entry,
 * a cut at a section edge, or a generic byte mutation. */
static void mutate_fuzz_pgf(uint8_t *font, size_t *size, size_t cap, const FuzzPgfLayout *layout) {
    static const uint32_t values[] = {
        0u, 1u, 2u, 3u, 4u, 7u, 8u, 15u, 16u, 17u, 31u, 32u, 33u, 127u, 128u, 255u, 256u,
        392u, 412u, 0x7fffu, 0x8000u, 0xffffu, 0x10000u, 1048576u, 1048577u,
        0x7fffffffu, 0x80000000u, 0xffffffffu
    };
    uint32_t value = values[fuzz_rand32() % (sizeof(values) / sizeof(values[0]))];
    if (fuzz_rand32() & 1u) value = fuzz_rand32() % 64u;
    switch (fuzz_rand32() % 6u) {
    case 0: {
        static const uint16_t u32_fields[] = { 0x08u, 0x0cu, 0x10u, 0x14u, 0x18u, 0x1cu,
                                               0x16cu, 0x170u, 0x188u, 0x190u };
        static const uint16_t u16_fields[] = { 0x00u, 0x02u, 0xb6u, 0xb8u, 0x18cu, 0x194u };
        unsigned pick = fuzz_rand32() % 20u;
        if (pick < 10u) put32le(font + u32_fields[pick], value);
        else if (pick < 16u) put16le(font + u16_fields[pick - 10u], (uint16_t)value);
        else font[0x102u + fuzz_rand32() % 4u] = (uint8_t)value;
        break;
    }
    case 1: {
        static const uint8_t field_at[] = { 0u, 14u, 21u, 28u, 35u, 42u, 44u, 55u };
        static const uint8_t field_bits[] = { 14u, 7u, 7u, 7u, 7u, 2u, 4u, 9u };
        uint32_t g = fuzz_rand32() % layout->glyph_count;
        size_t record = layout->record_offset[g];
        if (record + 16u > *size) break;
        if (fuzz_rand32() % 3u == 0u) {
            font[record + 8u + fuzz_rand32() % 8u] = (uint8_t)value;
        } else {
            unsigned f = fuzz_rand32() % 8u;
            fuzz_pgf_bits(font + record, 8u, field_at[f], field_bits[f], value);
        }
        break;
    }
    case 2: {
        if (fuzz_rand32() & 1u) {
            size_t length = layout->glyph_data_offset - layout->char_pointer_offset;
            fuzz_pgf_bits(font + layout->char_pointer_offset, length,
                          (uint64_t)(fuzz_rand32() % layout->glyph_count) * layout->char_pointer_bits,
                          layout->char_pointer_bits, value);
        } else {
            size_t length = layout->char_pointer_offset - layout->char_map_offset;
            fuzz_pgf_bits(font + layout->char_map_offset, length,
                          (uint64_t)(fuzz_rand32() % layout->code_span) * layout->char_map_bits,
                          layout->char_map_bits, value);
        }
        break;
    }
    case 3: {
        size_t edge = layout->section_end[fuzz_rand32() % layout->section_count];
        size_t cut = edge + fuzz_pick(0u, 8u);
        cut = cut > 4u ? cut - 4u : 0u;
        if (cut < *size) *size = cut;
        break;
    }
    case 4:
        mutate_buffer(font, size, cap);
        break;
    default: {
        /* A shadow-map code or a composite part code. */
        size_t at = layout->glyph_data_offset > 2u ? fuzz_rand32() % (*size - 1u) : 0u;
        put16le(font + at, (uint16_t)(fuzz_rand32() & 1u ? layout->first_code +
                                      fuzz_rand32() % (layout->code_span + 2u) : value));
        break;
    }
    }
}

#define FUZZ_PGF_INFO 0x08100000u
#define FUZZ_PGF_IMAGE 0x08100200u
#define FUZZ_PGF_TARGET 0x08200000u
#define FUZZ_PGF_GUARD 256u

static int fuzz_pgf_code(const FuzzPgfLayout *layout) {
    switch (fuzz_rand32() % 6u) {
    case 0: return -1;
    case 1: return (int)(fuzz_rand32() & 0xffffu);
    case 2: return (int)(fuzz_rand32() | 0x80000000u);
    case 3:
        return (int)(layout->first_code + fuzz_rand32() % (layout->code_span + 4u)) - 2;
    default:
        return (int)layout->glyph_code[fuzz_rand32() % layout->glyph_count];
    }
}

/* Draw into a guarded RAM target and check that no byte outside the rows the image
 * record describes changed; other targets (VRAM views, aliases, the end of the arena)
 * only have to stay inside what the reader validated. */
static int fuzz_pgf_draw(const PGF *p, const FuzzPgfLayout *layout) {
    /* Most records are drawable (a known format, a line wide enough for the width);
     * the rest take any field values. */
    bool plausible = fuzz_rand32() % 4u != 0u;
    uint32_t format = plausible ? fuzz_pick(0u, 4u) : fuzz_rand32() % 8u;
    uint16_t width = (uint16_t)(plausible ? fuzz_pick(1u, 160u) : fuzz_rand32());
    uint16_t height = (uint16_t)(plausible ? fuzz_pick(1u, 160u) : fuzz_rand32());
    static const uint8_t line_units[5] = { 1u, 1u, 2u, 6u, 8u }; /* half-bytes per pixel */
    uint16_t bpl = (uint16_t)(plausible
        ? ((uint32_t)width * line_units[format] + 1u) / 2u + fuzz_pick(0u, 8u)
        : fuzz_rand32());
    /* Positions are 26.6 fixed point; plausible ones overlap the buffer. */
    int32_t x = plausible ? ((int32_t)fuzz_pick(0u, width + 4u) - 4) * 64 + (int32_t)(fuzz_rand32() % 64u)
                          : (int32_t)fuzz_pick(0u, 64u * 200u) - 64 * 20;
    int32_t y = plausible ? ((int32_t)fuzz_pick(0u, height + 4u) - 4) * 64 + (int32_t)(fuzz_rand32() % 64u)
                          : (int32_t)fuzz_pick(0u, 64u * 200u) - 64 * 20;
    static const uint32_t targets[] = {
        FUZZ_PGF_TARGET, 0x04000000u, 0x04200000u + 0x40u, 0x04600000u, 0x44000100u,
        0x0bfff000u, 0x0bffff00u, 0x00000000u, 0x88200000u
    };
    unsigned target_pick = fuzz_rand32() % 4u == 0u ? 1u + fuzz_rand32() % 8u : 0u;
    uint32_t buffer = targets[target_pick];
    uint8_t *record = fuzz_guest(FUZZ_PGF_IMAGE);
    put32le(record, format);
    put32le(record + 4u, (uint32_t)x);
    put32le(record + 8u, (uint32_t)y);
    put16le(record + 0x0cu, width);
    put16le(record + 0x0eu, height);
    put16le(record + 0x10u, bpl);
    put16le(record + 0x12u, 0u);
    put32le(record + 0x14u, buffer);

    uint64_t extent = (uint64_t)height * bpl;
    /* A record larger than the guarded window is still drawn, unguarded: the arena
     * covers every span the reader can validate. */
    bool guarded = target_pick == 0u && extent <= 0x00800000u;
    uint8_t *base = fuzz_guest(FUZZ_PGF_TARGET);
    if (guarded) {
        memset(base - FUZZ_PGF_GUARD, 0xA5, (size_t)extent + 2u * FUZZ_PGF_GUARD);
    }
    int drawn = fuzz_rand32() & 1u
        ? pgf_draw_glyph(p, fuzz_pgf_code(layout), fuzz_pgf_code(layout), FUZZ_PGF_IMAGE)
        : pgf_draw_glyph_by_id(p, (int)fuzz_pick(0u, layout->glyph_count + 2u) - 1, FUZZ_PGF_IMAGE);
    if (guarded) {
        for (size_t i = 0; i < FUZZ_PGF_GUARD; i++) {
            assert(base[-(ptrdiff_t)FUZZ_PGF_GUARD + (ptrdiff_t)i] == 0xA5u);
            assert(base[(size_t)extent + i] == 0xA5u);
        }
    }
    return drawn;
}

/* Every font the builder makes stays inside the buffer it is given, however close to
 * the end its glyph payloads land. A small buffer reaches that edge in most builds; the
 * guard bytes after it catch a write past the end even without a sanitizer. */
static void test_fuzz_pgf_builder_bounds(void) {
    enum { BUILDS = 2000, GUARD = 64 };
    uint64_t saved_state = s_rng_state;
    s_rng_state = 0x9F0B0A2D5EEDF00DULL;
    uint8_t *font = (uint8_t *)malloc(FUZZ_PGF_MIN_CAP + GUARD);
    assert(font);
    unsigned near_end = 0;
    for (unsigned i = 0; i < BUILDS; i++) {
        memset(font + FUZZ_PGF_MIN_CAP, 0xA5, GUARD);
        FuzzPgfLayout layout;
        size_t size = build_fuzz_pgf(font, FUZZ_PGF_MIN_CAP, &layout);
        for (size_t b = 0; b < GUARD; b++) {
            if (font[FUZZ_PGF_MIN_CAP + b] != 0xA5u) {
                fprintf(stderr, "PGF_BUILDER_OVERRUN: build %u wrote byte %u past its %u-byte buffer\n",
                        i, (unsigned)b, FUZZ_PGF_MIN_CAP);
                assert(0);
            }
        }
        assert(size <= FUZZ_PGF_MIN_CAP);
        if (size + 64u > FUZZ_PGF_MIN_CAP) near_end++;
        PgfVerdict verdict;
        if (!pgf_validate_memory(font, size, &verdict)) {
            fprintf(stderr, "PGF_BUILDER_REFUSED: build %u refused (rule %d)\n", i, (int)verdict.refusal);
            assert(0);
        }
    }
    /* The check means something only if builds actually reach the end of the buffer. */
    assert(near_end > BUILDS / 10u);
    free(font);
    s_rng_state = saved_state;
    printf("[FUZZ] PGF builder stays inside its buffer (%u builds, %u within 64 bytes of the end)\n",
           (unsigned)BUILDS, near_end);
    fflush(stdout);
}

static void test_fuzz_pgf(unsigned iters) {
    printf("[FUZZ] Testing PGF font reader and glyph drawing (%u iterations)...\n", iters);
    fflush(stdout);
    fuzz_guest_install();

    uint8_t *font = (uint8_t *)malloc(FUZZ_PGF_CAP);
    assert(font);
    unsigned accepted = 0, drawn = 0;
    for (unsigned i = 0; i < iters; i++) {
        FuzzPgfLayout layout;
        size_t size = build_fuzz_pgf(font, FUZZ_PGF_CAP, &layout);
        PgfVerdict verdict;
        if (!pgf_validate_memory(font, size, &verdict)) {
            fprintf(stderr, "[FUZZ] PGF seed %u refused (rule %d)\n", i, (int)verdict.refusal);
            assert(0);
        }
        /* One seed in four is drawn as built; the rest take one to three changes. */
        if (i % 4u != 0u) {
            unsigned changes = fuzz_pick(1u, 3u);
            for (unsigned c = 0; c < changes && size > 8u; c++) {
                mutate_fuzz_pgf(font, &size, FUZZ_PGF_CAP, &layout);
            }
        }
        int valid = pgf_validate_memory(font, size, &verdict);
        PGF *p = pgf_open_memory(font, size);
        /* The open path and the validator apply the same rules in the same order. */
        assert((p != NULL) == (valid != 0));
        if (!p) {
            assert(verdict.refusal != PGF_REFUSE_NONE);
            continue;
        }
        accepted++;
        assert(verdict.refusal == PGF_REFUSE_NONE && verdict.glyph_count > 0u &&
               verdict.first_glyph <= verdict.last_glyph);
        pgf_get_font_info(p, FUZZ_PGF_INFO);
        for (unsigned k = 0; k < 6u; k++) {
            (void)pgf_has_char(p, fuzz_pgf_code(&layout));
            (void)pgf_get_char_info(p, fuzz_pgf_code(&layout), fuzz_pgf_code(&layout),
                                    FUZZ_PGF_INFO + 0x110u);
            if (fuzz_pgf_draw(p, &layout)) drawn++;
        }
        pgf_close(p);
    }
    free(font);
    fuzz_guest_remove();
    printf("[FUZZ] PGF font completed: %u/%u accepted, %u glyphs drawn, 0 crashes\n",
           accepted, iters, drawn);
    fflush(stdout);
}

/* -----------------------------------------------------------------------------
 * Archive VFS over XB mounts (#969)
 *
 * Several archives with several members each (nested directories, mixed case and
 * Shift-JIS names) are mounted with variants and a small cache, and every lookup is
 * checked against a model: the chosen member's folded key equals the query's, its
 * variant follows the precedence rule, and the bytes read at any offset are that
 * member's. Mutated archives that still mount are walked for crashes only.
 * -------------------------------------------------------------------------- */
#define FUZZ_VFS_MOUNTS 4u
#define FUZZ_VFS_MEMBERS 5u
#define FUZZ_VFS_PATH 64u

typedef struct {
    char path[FUZZ_VFS_PATH];
    uint8_t payload[96];
    size_t payload_len;
    /* Stored under the LZS tag with a compressed size of 0: the reader decodes it into a
     * fresh buffer, which the archive cache then holds. */
    bool lzs_stored;
} FuzzVfsMember;

typedef struct {
    FuzzVfsMember members[FUZZ_VFS_MEMBERS];
    size_t member_count;
    int variant;
    bool mounted;
} FuzzVfsMount;

static FuzzByteBuffer make_xb_members(const FuzzVfsMember *members, size_t count, bool be) {
    FuzzByteBuffer names = { 0 };
    for (size_t i = 0; i < count; i++) {
        size_t path_len = strlen(members[i].path);
        uint8_t len_byte = (uint8_t)path_len;
        uint8_t hash_byte = sjis_hash_byte((const uint8_t *)members[i].path, path_len);
        uint8_t zero = 0;
        bb_append(&names, &len_byte, 1);
        bb_append(&names, &hash_byte, 1);
        bb_append(&names, members[i].path, path_len);
        bb_append(&names, &zero, 1);
    }
    FuzzByteBuffer string_sec = { 0 };
    bb_u32(&string_sec, (uint32_t)names.size, be);
    bb_u32(&string_sec, 0, be);
    bb_append(&string_sec, names.data, names.size);
    bb_pad4(&string_sec);
    free(names.data);

    size_t data_start = 8u + count * 8u + string_sec.size;
    FuzzByteBuffer fst = { 0 };
    FuzzByteBuffer body = { 0 };
    for (size_t i = 0; i < count; i++) {
        size_t offset = data_start + body.size;
        assert((offset & 3u) == 0u);
        NkXbCompression tag = members[i].lzs_stored ? NK_XB_COMPRESSION_LZS : NK_XB_COMPRESSION_NONE;
        bb_u32(&fst, (uint32_t)members[i].payload_len, be);
        bb_u32(&fst, ((uint32_t)tag << 28) | (uint32_t)(offset / 4u), be);
        if (members[i].lzs_stored) {
            bb_u32(&body, (uint32_t)members[i].payload_len, be); /* expanded size */
            bb_u32(&body, 0u, be);                               /* stored: no compressed size */
        }
        bb_append(&body, members[i].payload, members[i].payload_len);
        bb_pad4(&body);
    }
    FuzzByteBuffer out = { 0 };
    static const uint8_t sig[4] = { 0x78, 0x65, 0x00, 0x01 };
    bb_append(&out, sig, 4);
    bb_u32(&out, (uint32_t)count, be);
    bb_append(&out, fst.data, fst.size);
    bb_append(&out, string_sec.data, string_sec.size);
    bb_append(&out, body.data, body.size);
    free(fst.data);
    free(string_sec.data);
    free(body.data);
    return out;
}

/* The archive key rule as archive_vfs.c states it: separators '/' or '\\', runs of them
 * collapsed and leading ones dropped, ASCII letters folded to lower case; a Shift-JIS
 * pair (a lead byte 0x81-0x9f or 0xe0-0xfc, then a trail byte 0x40-0x7e or 0x80-0xfc) is
 * one unit kept byte for byte, its trail byte neither folded nor a separator (audit
 * 2026-11-17 F-27cbd9cd); an empty, "." or ".." component or a trailing separator has no
 * key. */
static bool fuzz_vfs_fold(const char *path, char *out, size_t cap) {
    const char *p = path;
    size_t n = 0, component = 0;
    while (*p == '/' || *p == '\\') p++;
    while (*p) {
        unsigned char lead = (unsigned char)p[0];
        if (((lead >= 0x81u && lead <= 0x9fu) || (lead >= 0xe0u && lead <= 0xfcu)) && p[1]) {
            unsigned char trail = (unsigned char)p[1];
            if ((trail >= 0x40u && trail <= 0x7eu) || (trail >= 0x80u && trail <= 0xfcu)) {
                if (n + 2u >= cap) return false;
                out[n++] = (char)lead;
                out[n++] = (char)trail;
                p += 2;
                continue;
            }
        }
        if (*p == '/' || *p == '\\') {
            size_t len = n - component;
            if (len == 0u || (len == 1u && out[component] == '.') ||
                (len == 2u && out[component] == '.' && out[component + 1u] == '.')) return false;
            if (n + 1u >= cap) return false;
            out[n++] = '/';
            component = n;
            while (*p == '/' || *p == '\\') p++;
            continue;
        }
        char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (n + 1u >= cap) return false;
        out[n++] = c;
    }
    size_t len = n - component;
    if (len == 0u || (len == 1u && out[component] == '.') ||
        (len == 2u && out[component] == '.' && out[component + 1u] == '.')) return false;
    out[n] = '\0';
    return true;
}

static void fuzz_vfs_member_path(char *path, size_t cap) {
    static const char *const components[] = {
        "data", "Data", "MENU", "text", "Se", "bgm", "a", "B", "x.bin", "Font.PGF",
        "\x83\x41",             /* katakana, trail byte 'A' */
        "\x83\x61",             /* katakana, trail byte 'a' */
        "\x95\x5c\x8e\xa6",     /* two kanji, the first with trail byte 0x5c */
        "\x83\x5c" "a",         /* trail byte 0x5c inside a component */
        "\x82\x60" "Z",         /* full-width letter, trail byte 0x60 */
        "\x83\x5c"              /* one katakana whose trail byte is 0x5c */
    };
    size_t n = sizeof(components) / sizeof(components[0]);
    unsigned depth = fuzz_pick(1u, 3u);
    path[0] = '\0';
    for (unsigned d = 0; d < depth; d++) {
        const char *c = components[fuzz_rand32() % n];
        if (strlen(path) + strlen(c) + 2u >= cap) break;
        if (d) strcat(path, "/");
        strcat(path, c);
    }
}

/* A query for a stored path: letters flipped in case, separators turned to '\\' or
 * doubled, and a leading separator; a Shift-JIS pair is copied as it is, since its trail
 * byte is part of the character. Its fold equals the stored path's. */
static void fuzz_vfs_query(const char *path, char *out, size_t cap) {
    size_t n = 0;
    if (fuzz_rand32() & 1u) out[n++] = fuzz_rand32() & 1u ? '/' : '\\';
    for (const char *p = path; *p && n + 3u < cap; p++) {
        char c = *p;
        unsigned char lead = (unsigned char)c;
        unsigned char trail = (unsigned char)p[1];
        if (((lead >= 0x81u && lead <= 0x9fu) || (lead >= 0xe0u && lead <= 0xfcu)) &&
            ((trail >= 0x40u && trail <= 0x7eu) || (trail >= 0x80u && trail <= 0xfcu))) {
            out[n++] = c;
            out[n++] = p[1];
            p++;
            continue;
        }
        if (c == '/') {
            out[n++] = fuzz_rand32() & 1u ? '/' : '\\';
            if (fuzz_rand32() % 4u == 0u) out[n++] = '/';
            continue;
        }
        if (fuzz_rand32() & 1u) {
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        }
        out[n++] = c;
    }
    out[n] = '\0';
}

typedef struct {
    size_t mount;
    size_t entry;
} FuzzVfsRef;

/* Check one lookup against the model: the member found carries the query's key, its
 * variant is the one asked for (or, unqualified, the unqualified mount if any holds the
 * key, else the lowest variant), and its bytes read back at random offsets. */
static void fuzz_vfs_check_lookup(SrArchiveVfs *vfs, const FuzzVfsMount *mounts,
                                  const size_t *mount_slot, size_t mount_count,
                                  const char *query, int wanted) {
    char key[FUZZ_VFS_PATH * 2u];
    bool has_key = fuzz_vfs_fold(query, key, sizeof(key));
    int best_variant = INT_MAX;
    bool any = false;
    for (size_t m = 0; m < mount_count; m++) {
        if (!mounts[m].mounted) continue;
        for (size_t e = 0; e < mounts[m].member_count; e++) {
            char member_key[FUZZ_VFS_PATH * 2u];
            if (!has_key || !fuzz_vfs_fold(mounts[m].members[e].path, member_key,
                                           sizeof(member_key)) ||
                strcmp(member_key, key) != 0) continue;
            int v = mounts[m].variant;
            if (wanted >= 0 && v != wanted) continue;
            any = true;
            if (v < best_variant) best_variant = v;
        }
    }
    SrArchiveFile file;
    int found = sr_archive_vfs_lookup(vfs, query, wanted == -2 ? SR_ARCHIVE_VARIANT_AUTO : wanted,
                                      &file);
    assert(found == (int)any);
    if (!found) return;
    size_t m = SIZE_MAX;
    for (size_t i = 0; i < mount_count; i++) {
        if (mounts[i].mounted && mount_slot[i] == file.mount_index) m = i;
    }
    assert(m != SIZE_MAX && file.entry_index < mounts[m].member_count);
    const FuzzVfsMember *member = &mounts[m].members[file.entry_index];
    char member_key[FUZZ_VFS_PATH * 2u];
    assert(fuzz_vfs_fold(member->path, member_key, sizeof(member_key)) &&
           strcmp(member_key, key) == 0);
    assert(file.variant == mounts[m].variant && file.variant == best_variant);
    assert(file.size == member->payload_len);
    for (unsigned r = 0; r < 3u; r++) {
        uint8_t out[128];
        uint64_t offset = fuzz_pick(0u, (uint32_t)member->payload_len + 2u);
        size_t want = fuzz_pick(0u, sizeof(out));
        size_t got = SIZE_MAX;
        assert(sr_archive_vfs_read(vfs, &file, offset, out, want, &got) == NK_OK);
        size_t expect = offset >= member->payload_len ? 0u :
                        member->payload_len - (size_t)offset < want ?
                        member->payload_len - (size_t)offset : want;
        assert(got == expect);
        assert(got == 0u || memcmp(out, member->payload + offset, got) == 0);
    }
}

static void fuzz_vfs_walk(SrArchiveVfs *vfs, const char *dir, int wanted) {
    SrVfsDirList list;
    sr_vfs_dirlist_init(&list);
    int rc = sr_archive_vfs_list_dir(vfs, dir, wanted, &list);
    assert(rc == 1 || rc == -1);
    for (size_t i = 0; i < list.count; i++) {
        assert(list.entries[i].name[0] != '\0');
        assert(strlen(list.entries[i].name) < SR_VFS_NAME_MAX);
    }
    sr_vfs_dirlist_destroy(&list);
}

static void test_fuzz_archive_vfs(unsigned iters) {
    printf("[FUZZ] Testing archive VFS mounts, lookups and reads (%u iterations)...\n", iters);
    fflush(stdout);

    unsigned mounted_total = 0, mutated_mounted = 0, lookups = 0, refused_names = 0;
    unsigned cached_runs = 0;
    for (unsigned i = 0; i < iters; i++) {
        FuzzVfsMount mounts[FUZZ_VFS_MOUNTS];
        FuzzByteBuffer images[FUZZ_VFS_MOUNTS];
        size_t mount_slot[FUZZ_VFS_MOUNTS];
        size_t mount_count = fuzz_pick(1u, FUZZ_VFS_MOUNTS);
        bool mutate = i % 3u == 2u;
        bool be = (fuzz_rand32() & 1u) != 0u;
        memset(mounts, 0, sizeof(mounts));

        SrArchiveVfs vfs;
        sr_archive_vfs_init(&vfs);
        size_t cache_bytes_cap = SR_ARCHIVE_VFS_DEFAULT_CACHE_BYTES;
        size_t cache_entries_cap = SR_ARCHIVE_VFS_DEFAULT_CACHE_ENTRIES;
        if (fuzz_rand32() & 1u) {
            cache_bytes_cap = fuzz_pick(0u, 256u);
            cache_entries_cap = fuzz_pick(0u, 4u);
            assert(sr_archive_vfs_configure(&vfs, cache_bytes_cap, cache_entries_cap));
        }
        size_t slot = 0;
        for (size_t m = 0; m < mount_count; m++) {
            FuzzVfsMount *mount = &mounts[m];
            mount->variant = (int)fuzz_pick(0u, 3u) - 1;
            mount->member_count = fuzz_pick(1u, FUZZ_VFS_MEMBERS);
            for (size_t e = 0; e < mount->member_count; e++) {
                FuzzVfsMember *member = &mount->members[e];
                bool duplicate;
                do {
                    fuzz_vfs_member_path(member->path, sizeof(member->path));
                    duplicate = false;
                    char a[FUZZ_VFS_PATH * 2u], b[FUZZ_VFS_PATH * 2u];
                    for (size_t o = 0; o < e; o++) {
                        if (strcmp(mount->members[o].path, member->path) == 0 ||
                            (fuzz_vfs_fold(mount->members[o].path, a, sizeof(a)) &&
                             fuzz_vfs_fold(member->path, b, sizeof(b)) && strcmp(a, b) == 0)) {
                            duplicate = true;
                        }
                    }
                } while (duplicate);
                member->payload_len = fuzz_pick(1u, sizeof(member->payload));
                for (size_t b = 0; b < member->payload_len; b++) {
                    member->payload[b] = (uint8_t)fuzz_rand32();
                }
                member->lzs_stored = (fuzz_rand32() & 1u) != 0u;
            }
            images[m] = make_xb_members(mount->members, mount->member_count, be);
            bool names_fold = true;
            for (size_t e = 0; e < mount->member_count; e++) {
                char key[FUZZ_VFS_PATH * 2u];
                if (!fuzz_vfs_fold(mount->members[e].path, key, sizeof(key))) names_fold = false;
            }
            if (mutate) {
                for (unsigned c = fuzz_pick(1u, 3u); c > 0u; c--) {
                    mutate_buffer(images[m].data, &images[m].size, images[m].size);
                }
            }
            NkResult result = images[m].size == 0u ? NK_ERROR_INVALID_XB :
                sr_archive_vfs_mount_memory(&vfs, images[m].data, images[m].size,
                                            "fuzz.xb", be, mount->variant, NULL);
            if (!mutate) {
                /* An archive that parses mounts unless a member name has no key; such an
                 * archive is refused as invalid, never reported as out of memory. */
                if (names_fold) {
                    assert(result == NK_OK);
                } else {
                    assert(result == NK_ERROR_INVALID_XB);
                    refused_names++;
                }
            }
            if (result == NK_OK) {
                mount->mounted = true;
                mount_slot[m] = slot++;
                mounted_total++;
                if (mutate) mutated_mounted++;
            }
        }
        assert(sr_archive_vfs_mount_count(&vfs) == slot);
        assert(sr_archive_vfs_finalize(&vfs));

        for (unsigned q = 0; q < 8u; q++) {
            size_t m = fuzz_rand32() % mount_count;
            const FuzzVfsMount *mount = &mounts[m];
            const char *path = mount->members[fuzz_rand32() % mount->member_count].path;
            char query[FUZZ_VFS_PATH * 3u];
            fuzz_vfs_query(path, query, sizeof(query));
            int wanted = fuzz_rand32() % 3u == 0u ? (int)fuzz_pick(0u, 2u) : -2;
            if (!mutate) {
                fuzz_vfs_check_lookup(&vfs, mounts, mount_slot, mount_count, query, wanted);
                lookups++;
            } else {
                SrArchiveFile file;
                if (sr_archive_vfs_lookup(&vfs, query, wanted == -2 ? SR_ARCHIVE_VARIANT_AUTO : wanted,
                                          &file)) {
                    uint8_t out[160];
                    size_t got = 0;
                    if (sr_archive_vfs_read(&vfs, &file, fuzz_pick(0u, 200u), out,
                                            fuzz_pick(0u, sizeof(out)), &got) == NK_OK) {
                        assert(got <= sizeof(out) && got <= file.size);
                    }
                }
            }
            /* Directories along the path, and the root. */
            char dir[FUZZ_VFS_PATH * 3u];
            snprintf(dir, sizeof(dir), "%s", query);
            char *cut = strrchr(dir, fuzz_rand32() & 1u ? '/' : '\\');
            if (cut) *cut = '\0';
            else dir[0] = '\0';
            fuzz_vfs_walk(&vfs, dir, wanted == -2 ? SR_ARCHIVE_VARIANT_AUTO : wanted);
        }
        fuzz_vfs_walk(&vfs, "", SR_ARCHIVE_VARIANT_AUTO);
        /* The cache stays within the limits this run configured, not only the defaults. */
        assert(sr_archive_vfs_cache_bytes(&vfs) <= cache_bytes_cap);
        assert(sr_archive_vfs_cache_entry_count(&vfs) <= cache_entries_cap);
        if (sr_archive_vfs_cache_entry_count(&vfs) > 0u) cached_runs++;
        sr_archive_vfs_destroy(&vfs);
        for (size_t m = 0; m < mount_count; m++) free(images[m].data);
    }
    /* Decoded members fill the cache in most runs; a run of a few iterations may not. */
    assert(iters < 20u || cached_runs > 0u);
    printf("[FUZZ] Archive VFS completed: %u archives mounted (%u of them mutated), "
           "%u lookups checked against the model, %u archives refused for a keyless name, "
           "%u runs ended with a filled cache, 0 crashes\n", mounted_total, mutated_mounted,
           lookups, refused_names, cached_runs);
    fflush(stdout);
}

/* ---- cheat files (src/core/nk_cheats.h, #2639) -------------------------------------------------
 *
 * The reader, the load-time checks and the applier, on a synthetic guest: 64 KiB of user memory
 * with a stretch of "translated code" in it. The guest's callbacks are the oracle. Whatever the
 * file says, a read or a write must lie whole inside user memory, and no write may touch the
 * code stretch; a cheat that could do either has to be refused at load or held for the frame. */

#define FUZZ_CHEAT_BASE 0x08800000u
#define FUZZ_CHEAT_SIZE 0x10000u
#define FUZZ_CHEAT_CODE_START 0x4000u
#define FUZZ_CHEAT_CODE_SIZE 0x100u
/* A second stretch that is data when a file is read and code from a later frame on, as the
 * memory of a module bound after the start is. */
#define FUZZ_CHEAT_LATE_START 0x8000u
#define FUZZ_CHEAT_LATE_SIZE 0x40u

typedef struct {
    uint8_t ram[FUZZ_CHEAT_SIZE];
    uint64_t written;
    uint32_t buttons;
    bool late_code;
} FuzzCheatGuest;

static void fuzz_cheat_span(uint32_t addr, uint32_t size) {
    assert(size != 0u && addr >= FUZZ_CHEAT_BASE && addr - FUZZ_CHEAT_BASE < FUZZ_CHEAT_SIZE &&
           size <= FUZZ_CHEAT_SIZE - (addr - FUZZ_CHEAT_BASE));
}

static bool fuzz_cheat_is_code(void *ctx, uint32_t addr, uint32_t size) {
    const FuzzCheatGuest *guest = (const FuzzCheatGuest *)ctx;
    const uint64_t lo = addr, hi = (uint64_t)addr + size;
    const uint64_t code = (uint64_t)FUZZ_CHEAT_BASE + FUZZ_CHEAT_CODE_START;
    const uint64_t late = (uint64_t)FUZZ_CHEAT_BASE + FUZZ_CHEAT_LATE_START;
    if (size == 0u) return false;
    if (lo < code + FUZZ_CHEAT_CODE_SIZE && code < hi) return true;
    return guest->late_code && lo < late + FUZZ_CHEAT_LATE_SIZE && late < hi;
}

static void fuzz_cheat_read(void *ctx, uint32_t addr, void *out, uint32_t size) {
    FuzzCheatGuest *guest = (FuzzCheatGuest *)ctx;
    fuzz_cheat_span(addr, size);
    memcpy(out, guest->ram + (addr - FUZZ_CHEAT_BASE), size);
}

static void fuzz_cheat_write(void *ctx, uint32_t addr, const void *in, uint32_t size) {
    FuzzCheatGuest *guest = (FuzzCheatGuest *)ctx;
    fuzz_cheat_span(addr, size);
    assert(!fuzz_cheat_is_code(ctx, addr, size));
    memcpy(guest->ram + (addr - FUZZ_CHEAT_BASE), in, size);
    guest->written += size;
}

static uint32_t fuzz_cheat_buttons(void *ctx) {
    return ((const FuzzCheatGuest *)ctx)->buttons;
}

static const char s_valid_cheat_file[] =
    "_S TEST-00001\n"
    "_G A made-up game\n"
    "_C1 Writes\n"
    "_L 0x00000100 0x000000AB\n"
    "_L 0x10000102 0x0000BEEF\n"
    "_L 0x20000104 0xDEADBEEF\n"
    "_C1 Add and subtract\n"
    "_L 0x30100005 0x00000110\n"
    "_L 0x30400003 0x00000112\n"
    "_L 0x30500000 0x00000114\n"
    "_L 0x00010000 0x00000000\n"
    "_C1 Multi-writes\n"
    "_L 0x40000120 0x00030002\n"
    "_L 0x00000010 0x00000001\n"
    "_L 0x80000140 0x00040001\n"
    "_L 0x00000020 0x00000001\n"
    "_L 0x80000150 0x00020002\n"
    "_L 0x10001000 0x00000100\n"
    "_C1 Copy\n"
    "_L 0x50000160 0x00000008\n"
    "_L 0x00000170 0x00000000\n"
    "_C1 Pointer\n"
    "_L 0x60000180 0x11223344\n"
    "_L 0x00020002 0x00000010\n"
    "_L 0x20000004 0x00000000\n"
    "_C1 Bits // a comment\n"
    "_L 0x70000190 0x0000000F\n"
    "_L 0x70000192 0x00030F0F\n"
    "_L 0x70000194 0x000400FF # another\n"
    "_C1 Conditions\n"
    "_L 0xD00001A0 0x00001234\n"
    "_L 0x000001A4 0x00000001\n"
    "_L 0xD00001B0 0x400001B4\n"
    "_L 0x00000001 0x00000002\n"
    "_L 0x000001B8 0x00000001\n"
    "_L 0xE1020034 0x000001C0\n"
    "_L 0x000001C1 0x00000011\n"
    "_L 0x000001C2 0x00000022\n"
    "_L 0xD0000000 0x10004000\n"
    "_L 0x000001D0 0x00000099\n"
    "_C0 Off\n"
    "_L 0x000001E0 0x00000077\n"
    "_S TEST-00002\n"
    "_C1 Another disc's\n"
    "_L 0x000001E1 0x00000077\n";

/* What a loaded set must say about itself, and what three frames of it must do to the guest. */
static void fuzz_cheat_set_runs(NkCheatSet *set, FuzzCheatGuest *guest, const NkCheatHost *host) {
    NkCheatSummary sum;
    uint32_t on = 0u, off = 0u, refused = 0u;
    uint8_t code[FUZZ_CHEAT_CODE_SIZE];
    nk_cheats_summary(set, &sum);
    for (size_t i = 0; i < nk_cheats_count(set); i++) {
        NkCheatInfo info;
        assert(nk_cheats_info(set, i, &info));
        assert(info.name != NULL && info.name[0] != '\0' && strlen(info.name) < NK_CHEATS_NAME_MAX);
        assert(info.reason != NULL && strlen(info.reason) < NK_CHEATS_REASON_MAX && info.file_line > 0u);
        if (info.state == NK_CHEAT_ON) {
            on++;
            assert(info.refused_line == 0u && info.reason[0] == '\0');
        } else if (info.state == NK_CHEAT_REFUSED) {
            refused++;
            assert(info.refused_line >= info.file_line && info.reason[0] != '\0');
        } else {
            assert(info.state == NK_CHEAT_OFF);
            off++;
            assert((info.refused_line == 0u) == (info.reason[0] == '\0'));
        }
    }
    assert(!nk_cheats_info(set, nk_cheats_count(set), &(NkCheatInfo){0}));
    assert(sum.on == on && sum.off == off && sum.refused == refused);
    assert(nk_cheats_note_count(set) <= NK_CHEATS_MAX_NOTES && nk_cheats_note_count(set) <= sum.notes);
    for (size_t i = 0; i < nk_cheats_note_count(set); i++) assert(nk_cheats_note(set, i) != NULL);
    assert(nk_cheats_note(set, nk_cheats_note_count(set)) == NULL);
    memcpy(code, guest->ram + FUZZ_CHEAT_CODE_START, sizeof(code));
    for (int frame = 0; frame < 3; frame++) {
        guest->written = 0u;
        guest->buttons = fuzz_rand32();
        uint32_t applied = nk_cheats_apply(set, host);
        assert(applied <= on);
        /* A cheat writes at most its frame limit, and a held one puts back no more than that. */
        assert(guest->written <= (uint64_t)on * 2u * NK_CHEATS_MAX_FRAME_BYTES);
        assert(memcmp(code, guest->ram + FUZZ_CHEAT_CODE_START, sizeof(code)) == 0);
        if (on == 0u) assert(guest->written == 0u);
    }
}


/* ---- cheat files against a second reading (review of #2652) -------------------------------------
 *
 * Files are made code by code, with addresses and counts drawn at the edges: the two ends of
 * user memory, the code stretch, and a stretch that becomes code on the third frame. Every
 * frame of every cheat the reader accepts is compared with a second reading of the same lines:
 * a line-by-line interpreter written from the table of code forms in nk_cheats.h. It shares
 * nothing with the applier (no operation list, no undo journal): it works on a copy of memory
 * and throws the copy away when a code cannot run, which is the whole-or-nothing rule. */

typedef struct {
    uint32_t a, b;
} FuzzRefLine;

static bool fuzz_ref_ok(const FuzzCheatGuest *guest, uint32_t addr, uint64_t size, bool write) {
    if (addr < FUZZ_CHEAT_BASE || addr - FUZZ_CHEAT_BASE >= FUZZ_CHEAT_SIZE ||
        size > FUZZ_CHEAT_SIZE - (addr - FUZZ_CHEAT_BASE)) {
        return false;
    }
    return !(write && fuzz_cheat_is_code((void *)(uintptr_t)guest, addr, (uint32_t)size));
}

static uint32_t fuzz_ref_get(const uint8_t *ram, uint32_t addr, unsigned size) {
    uint32_t v = 0u;
    for (unsigned i = 0; i < size; i++) v |= (uint32_t)ram[addr - FUZZ_CHEAT_BASE + i] << (8u * i);
    return v;
}

static void fuzz_ref_put(uint8_t *ram, uint32_t addr, unsigned size, uint32_t v) {
    for (unsigned i = 0; i < size; i++) ram[addr - FUZZ_CHEAT_BASE + i] = (uint8_t)(v >> (8u * i));
}

static bool fuzz_ref_compare(unsigned how, uint32_t memory, uint32_t value) {
    return how == 0u ? memory == value : how == 1u ? memory != value : how == 2u ? memory < value : memory > value;
}

/* Runs one accepted cheat's lines on ram. False when a code cannot run on this frame. */
static bool fuzz_ref_run(const FuzzCheatGuest *guest, uint8_t *ram, const FuzzRefLine *l, size_t n) {
    for (size_t i = 0; i < n;) {
        const uint32_t a = l[i].a, b = l[i].b;
        const uint32_t addr = FUZZ_CHEAT_BASE + (a & 0x0FFFFFFFu);
        const unsigned type = a >> 28;
        if (type <= 2u) {
            const unsigned size = 1u << type;
            if (!fuzz_ref_ok(guest, addr, size, true)) return false;
            fuzz_ref_put(ram, addr, size, b);
            i += 1u;
        } else if (type == 3u) {
            const unsigned form = (a >> 20) & 0xFu, size = form <= 2u ? 1u : form <= 4u ? 2u : 4u;
            const uint32_t at = FUZZ_CHEAT_BASE + (b & 0x0FFFFFFFu);
            const uint32_t value = size == 4u ? l[i + 1u].a : (a & 0xFFFFu);
            if (!fuzz_ref_ok(guest, at, size, true)) return false;
            fuzz_ref_put(ram, at, size, (form & 1u) ? fuzz_ref_get(ram, at, size) + value
                                                    : fuzz_ref_get(ram, at, size) - value);
            i += size == 4u ? 2u : 1u;
        } else if (type == 4u || type == 8u) {
            const unsigned size = type == 4u ? 4u : (l[i + 1u].a >> 16) == 0x1000u ? 2u : 1u;
            const uint32_t count = b >> 16, step = (b & 0xFFFFu) * size;
            const uint32_t value = size == 2u ? (l[i + 1u].a & 0xFFFFu) : l[i + 1u].a;
            /* The run is one thing: its whole extent has to be writable, gaps included. */
            if (!fuzz_ref_ok(guest, addr, (uint64_t)(count - 1u) * step + size, true)) return false;
            for (uint32_t k = 0; k < count; k++) fuzz_ref_put(ram, addr + k * step, size, value + k * l[i + 1u].b);
            i += 2u;
        } else if (type == 5u) {
            const uint32_t to = FUZZ_CHEAT_BASE + (l[i + 1u].a & 0x0FFFFFFFu);
            if (!fuzz_ref_ok(guest, addr, b, false) || !fuzz_ref_ok(guest, to, b, true)) return false;
            memmove(ram + (to - FUZZ_CHEAT_BASE), ram + (addr - FUZZ_CHEAT_BASE), b);
            i += 2u;
        } else if (type == 6u) {
            const unsigned form = (l[i + 1u].a >> 16) & 0xFu, size = form % 3u == 0u ? 1u : form % 3u == 1u ? 2u : 4u;
            const uint32_t extra = (l[i + 1u].a & 0xFFFFu) - 1u;
            uint32_t pointer, target;
            if (!fuzz_ref_ok(guest, addr, 4u, false)) return false;
            pointer = fuzz_ref_get(ram, addr, 4u);
            for (uint32_t k = 0; k < extra; k++) {
                const uint32_t words[2] = { l[i + 2u + k].a, l[i + 2u + k].b };
                for (unsigned w = 0; w < 2u; w++) {
                    uint32_t at;
                    if (w == 1u && words[1] == 0u) break;
                    at = ((words[w] >> 28) == 3u ? pointer - (words[w] & 0x0FFFFFFFu)
                                                 : pointer + (words[w] & 0x0FFFFFFFu)) & 0x3FFFFFFFu;
                    if (!fuzz_ref_ok(guest, at, 4u, false)) return false;
                    pointer = fuzz_ref_get(ram, at, 4u);
                }
            }
            target = (form >= 3u ? pointer - l[i + 1u].b : pointer + l[i + 1u].b) & 0x3FFFFFFFu;
            if (!fuzz_ref_ok(guest, target, size, true)) return false;
            fuzz_ref_put(ram, target, size, b);
            i += 2u + extra;
        } else if (type == 7u) {
            const unsigned form = b >> 16, size = (form & 1u) ? 2u : 1u;
            uint32_t old;
            if (!fuzz_ref_ok(guest, addr, size, true)) return false;
            old = fuzz_ref_get(ram, addr, size);
            fuzz_ref_put(ram, addr, size, form <= 1u ? (old | (b & 0xFFFFu)) : form <= 3u ? (old & (b & 0xFFFFu))
                                                                                        : (old ^ (b & 0xFFFFu)));
            i += 1u;
        } else if (type == 0xDu && ((b >> 28) == 0u || (b >> 28) == 2u)) {
            const unsigned size = (b >> 28) == 0u ? 2u : 1u;
            if (!fuzz_ref_ok(guest, addr, size, false)) return false;
            i += fuzz_ref_compare((b >> 20) & 0xFu, fuzz_ref_get(ram, addr, size), b & (size == 1u ? 0xFFu : 0xFFFFu))
                     ? 1u : 2u;
        } else if (type == 0xDu && ((b >> 28) == 1u || (b >> 28) == 3u)) {
            const bool all_held = (guest->buttons & (b & 0x0FFFFFFFu)) == (b & 0x0FFFFFFFu);
            i += all_held == ((b >> 28) == 1u) ? 1u : 2u + (a & 0xFFu);
        } else if (type == 0xDu) {
            const unsigned size = 1u << l[i + 1u].b;
            const uint32_t other = FUZZ_CHEAT_BASE + (b & 0x0FFFFFFFu);
            if (!fuzz_ref_ok(guest, addr, size, false) || !fuzz_ref_ok(guest, other, size, false)) return false;
            i += fuzz_ref_compare((b >> 28) - 4u, fuzz_ref_get(ram, addr, size), fuzz_ref_get(ram, other, size))
                     ? 2u : 2u + l[i + 1u].a;
        } else {
            const unsigned size = (a >> 24) == 0xE1u ? 1u : 2u;
            const uint32_t at = FUZZ_CHEAT_BASE + (b & 0x0FFFFFFFu);
            assert(type == 0xEu);   /* the reader accepts no other type */
            if (!fuzz_ref_ok(guest, at, size, false)) return false;
            i += fuzz_ref_compare(b >> 28, fuzz_ref_get(ram, at, size), a & (size == 1u ? 0xFFFFu >> 8 : 0xFFFFu))
                     ? 1u : 1u + ((a >> 16) & 0xFFu);
        }
    }
    return true;
}

/* An offset into user memory, most often at an edge. */
static uint32_t fuzz_ref_offset(void) {
    static const uint32_t edges[] = { 0u, FUZZ_CHEAT_CODE_START, FUZZ_CHEAT_CODE_START + FUZZ_CHEAT_CODE_SIZE,
                                      FUZZ_CHEAT_LATE_START, FUZZ_CHEAT_LATE_START + FUZZ_CHEAT_LATE_SIZE,
                                      FUZZ_CHEAT_SIZE };
    const uint32_t r = fuzz_rand32();
    if ((r & 3u) == 0u) return (r >> 8) % FUZZ_CHEAT_SIZE;
    return edges[(r >> 4) % (sizeof(edges) / sizeof(edges[0]))] + ((r >> 12) % 13u) - 6u;
}

#define FUZZ_REF_CHEATS 4u
#define FUZZ_REF_LINES 24u

/* Appends formatted text to the NUL-terminated `text` of `cap` bytes that holds `*used`
 * characters. The new length is measured from the text, not taken from what vsnprintf says it
 * would have written, so it never passes the buffer; the harness sizes its buffer for every
 * line it can make, and text that does not fit whole stops it. */
static void fuzz_cheat_text_addf(char *text, size_t cap, size_t *used, const char *fmt, ...) {
    va_list args;
    size_t room;
    int wrote;
    assert(*used < cap);
    room = cap - *used - 1u;
    va_start(args, fmt);
    wrote = vsnprintf(text + *used, cap - *used, fmt, args);
    va_end(args);
    assert(wrote >= 0 && (size_t)wrote <= room);
    *used += strlen(text + *used);
}

static void test_fuzz_cheats_reference(unsigned iters) {
    static const uint32_t pointer_cells[] = { 0x100u, 0x104u, 0x108u, 0x10Cu };
    const NkCheatConfig config = { .disc_id = NULL, .user_base = FUZZ_CHEAT_BASE,
                                   .user_end = FUZZ_CHEAT_BASE + FUZZ_CHEAT_SIZE };
    FuzzCheatGuest *guest = (FuzzCheatGuest *)calloc(1u, sizeof(*guest));
    uint8_t *want = (uint8_t *)malloc(FUZZ_CHEAT_SIZE), *trial = (uint8_t *)malloc(FUZZ_CHEAT_SIZE);
    unsigned accepted = 0u, refused = 0u, applied_frames = 0u, held_frames = 0u;
    printf("[FUZZ] Testing cheat files against a second reading (%u iterations)...\n", iters);
    fflush(stdout);
    assert(guest && want && trial);
    const NkCheatHost host = { guest, fuzz_cheat_read, fuzz_cheat_write, fuzz_cheat_is_code, fuzz_cheat_buttons, NULL };
    for (unsigned iter = 0; iter < iters; iter++) {
        FuzzRefLine lines[FUZZ_REF_CHEATS][FUZZ_REF_LINES];
        size_t counts[FUZZ_REF_CHEATS];
        char text[FUZZ_REF_CHEATS * (FUZZ_REF_LINES * 28u + 16u)];
        char err[128];
        size_t used = 0u;
        const unsigned cheats = 1u + fuzz_rand32() % FUZZ_REF_CHEATS;
        NkCheatSet *set;
        for (uint32_t i = 0; i < FUZZ_CHEAT_SIZE; i++) guest->ram[i] = (uint8_t)fuzz_rand32();
        for (size_t p = 0; p < sizeof(pointer_cells) / sizeof(pointer_cells[0]); p++) {
            const uint32_t pointer = (fuzz_rand32() & 1u) ? FUZZ_CHEAT_BASE + fuzz_ref_offset() : fuzz_rand32();
            fuzz_ref_put(guest->ram, FUZZ_CHEAT_BASE + pointer_cells[p], 4u, pointer);
        }
        for (unsigned c = 0; c < cheats; c++) {
            const unsigned codes = 1u + fuzz_rand32() % 4u;
            size_t n = 0u;
            for (unsigned k = 0; k < codes && n + 6u <= FUZZ_REF_LINES; k++) {
                const uint32_t r = fuzz_rand32(), at = fuzz_ref_offset() & 0x0FFFFFFFu;
                const uint32_t small = (r >> 8) & 0xFFu, count = 1u + ((r >> 16) % 9u), step = (r >> 20) % 5u;
                FuzzRefLine *l = &lines[c][n];
                switch (r % 12u) {
                case 0: l[0].a = at; l[0].b = small; n += 1u; break;
                case 1: l[0].a = 0x10000000u | at; l[0].b = (r >> 8) & 0xFFFFu; n += 1u; break;
                case 2: l[0].a = 0x20000000u | at; l[0].b = fuzz_rand32(); n += 1u; break;
                case 3:
                    l[0].a = 0x30000000u | ((1u + (r >> 4) % 4u) << 20) | small; l[0].b = at; n += 1u;
                    if (((l[0].a >> 20) & 0xFu) <= 2u) l[0].a &= 0xFFF000FFu;
                    break;
                case 4: l[0].a = 0x30500000u + ((r & 0x10u) << 16); l[0].b = at; l[1].a = fuzz_rand32(); l[1].b = 0u; n += 2u; break;
                case 5: l[0].a = 0x40000000u | at; l[0].b = (count << 16) | step; l[1].a = fuzz_rand32(); l[1].b = small; n += 2u; break;
                case 6:
                    l[0].a = 0x80000000u | at; l[0].b = (count << 16) | step; l[1].b = small; n += 2u;
                    l[1].a = (r & 0x10u) ? (0x10000000u | ((r >> 8) & 0xFFFFu)) : small;
                    break;
                case 7: l[0].a = 0x50000000u | at; l[0].b = 1u + (r >> 8) % 40u; l[1].a = fuzz_ref_offset() & 0x0FFFFFFFu; l[1].b = 0u; n += 2u; break;
                case 8:
                    l[0].a = 0x60000000u | pointer_cells[(r >> 4) % 4u]; l[0].b = small;
                    l[1].a = (((r >> 12) % 6u) << 16) | (1u + ((r >> 20) & 1u)); l[1].b = (r >> 24) % 9u; n += 2u;
                    if ((l[1].a & 0xFFFFu) == 2u) { l[2].a = ((r & 0x20u) ? 0x30000000u : 0x20000000u) | ((r >> 26) % 9u); l[2].b = 0u; n += 1u; }
                    break;
                case 9: l[0].a = 0x70000000u | at; l[0].b = (((r >> 4) % 6u) << 16) | small; n += 1u; break;
                case 10:   /* a one-line test, then the line it guards */
                    l[0].a = 0xD0000000u | at; l[0].b = (((r >> 4) % 4u) << 20) | small;
                    l[1].a = 0x00000200u + (r >> 24); l[1].b = small; n += 2u;
                    break;
                default:   /* a button test, an address test or a multi-line test, guarding two lines */
                    if ((r & 0x30u) == 0u) { l[0].a = 0xD0000001u; l[0].b = 0x10000000u | (1u << ((r >> 8) % 16u)) | ((r & 0x40u) << 23); n += 1u; }
                    else if ((r & 0x30u) == 0x10u) { l[0].a = 0xD0000000u | at; l[0].b = ((4u + (r >> 8) % 2u) << 28) | (fuzz_ref_offset() & 0x0FFFFFFFu); l[1].a = 2u; l[1].b = (r >> 12) % 3u; n += 2u; }
                    else { l[0].a = 0xE1020000u | small; l[0].b = (((r >> 8) % 4u) << 28) | at; n += 1u; }
                    lines[c][n].a = 0x00000300u + (r >> 24); lines[c][n].b = small;
                    lines[c][n + 1u].a = 0x00000400u + (r >> 24); lines[c][n + 1u].b = small;
                    n += 2u;
                    break;
                }
            }
            counts[c] = n;
            fuzz_cheat_text_addf(text, sizeof(text), &used, "_C1 c%u\n", c);
            for (size_t i = 0; i < n; i++) {
                fuzz_cheat_text_addf(text, sizeof(text), &used, "_L 0x%08lX 0x%08lX\n",
                                     (unsigned long)lines[c][i].a, (unsigned long)lines[c][i].b);
            }
        }
        guest->late_code = false;
        set = nk_cheats_load(text, used, &config, &host, err, sizeof(err));
        assert(set && nk_cheats_count(set) == cheats);
        for (int frame = 0; frame < 4; frame++) {
            uint32_t expect_applied = 0u;
            guest->late_code = frame >= 2;
            guest->buttons = fuzz_rand32() & 0x0000FFFFu;
            memcpy(want, guest->ram, FUZZ_CHEAT_SIZE);
            for (unsigned c = 0; c < cheats; c++) {
                NkCheatInfo info;
                assert(nk_cheats_info(set, c, &info));
                if (frame == 0) {
                    if (info.state == NK_CHEAT_ON) accepted++;
                    else refused++;
                }
                if (info.state != NK_CHEAT_ON) continue;
                memcpy(trial, want, FUZZ_CHEAT_SIZE);
                if (fuzz_ref_run(guest, trial, lines[c], counts[c])) {
                    memcpy(want, trial, FUZZ_CHEAT_SIZE);
                    expect_applied++;
                    applied_frames++;
                } else {
                    held_frames++;
                }
            }
            if (nk_cheats_apply(set, &host) != expect_applied || memcmp(want, guest->ram, FUZZ_CHEAT_SIZE) != 0) {
                fprintf(stderr, "cheat reference mismatch at iteration %u, frame %d:\n%s", iter, frame, text);
                assert(!"the applier and the second reading disagree");
            }
        }
        nk_cheats_free(set);
    }
    /* The comparison is worth something only if it saw accepted cheats, applied and held. */
    if (iters >= 100u) assert(accepted > iters / 8u && refused > 0u && applied_frames > iters / 8u && held_frames > 0u);
    free(trial);
    free(want);
    free(guest);
    printf("[FUZZ] Cheat files against a second reading completed: %u cheats accepted, %u refused, "
           "%u cheat-frames applied and %u held, 0 mismatches\n", accepted, refused, applied_frames, held_frames);
    fflush(stdout);
}

static void test_fuzz_cheats(unsigned iters) {
    printf("[FUZZ] Testing cheat file reader and applier (%u iterations)...\n", iters);
    fflush(stdout);

    const char *cheat_path = SR_SELFTEST_BUILD_ROOT "/fuzz_cheats_temp.ini";
    const size_t seed_size = strlen(s_valid_cheat_file);
    const size_t cap = seed_size * 2u + 64u;
    const NkCheatConfig config = { .disc_id = "test00001", .user_base = FUZZ_CHEAT_BASE,
                                   .user_end = FUZZ_CHEAT_BASE + FUZZ_CHEAT_SIZE };
    FuzzCheatGuest *guest = (FuzzCheatGuest *)malloc(sizeof(*guest));
    uint8_t *mutated = (uint8_t *)malloc(cap);
    char err[160];
    assert(guest != NULL && mutated != NULL);
    const NkCheatHost host = { guest, fuzz_cheat_read, fuzz_cheat_write, fuzz_cheat_is_code,
                               fuzz_cheat_buttons, NULL };

    /* The seed itself: every cheat for this disc is accepted, and all of them apply. */
    memset(guest, 0, sizeof(*guest));
    {
        NkCheatSummary sum;
        NkCheatSet *set = nk_cheats_load(s_valid_cheat_file, seed_size, &config, &host, err, sizeof(err));
        assert(set != NULL);
        nk_cheats_summary(set, &sum);
        assert(sum.on == 7u && sum.off == 1u && sum.refused == 0u && sum.other_game == 1u && sum.notes == 0u);
        /* The pointer cheat's two hops: [0x180] -> 0x200, [0x204] -> 0x300, then + 0x10. */
        guest->ram[0x181] = 0x02u; guest->ram[0x182] = 0x80u; guest->ram[0x183] = 0x08u;
        guest->ram[0x205] = 0x03u; guest->ram[0x206] = 0x80u; guest->ram[0x207] = 0x08u;
        assert(nk_cheats_apply(set, &host) == 7u);
        assert(guest->ram[0x100] == 0xABu && guest->ram[0x310] == 0x44u && guest->ram[0x313] == 0x11u);
        nk_cheats_free(set);
    }

    unsigned loaded = 0, from_file = 0, with_on = 0, with_refused = 0;
    for (unsigned i = 0; i < iters; i++) {
        size_t cur_size = seed_size;
        memcpy(mutated, s_valid_cheat_file, seed_size);
        if ((i & 1u) == 0u) {
            /* Keep the lines well formed and change their digits, so the checks and the applier
             * see codes and not only broken text. */
            unsigned changes = 1u + fuzz_rand32() % 6u;
            while (changes-- != 0u) {
                size_t at = fuzz_rand32() % seed_size;
                while (at < seed_size && !(mutated[at] == 'x' && at > 0u && mutated[at - 1u] == '0')) at++;
                if (at + 9u > seed_size) continue;
                mutated[at + 1u + fuzz_rand32() % 8u] = (uint8_t)"0123456789ABCDEFabcdef"[fuzz_rand32() % 22u];
            }
        } else {
            mutate_buffer(mutated, &cur_size, cap);
        }
        /* The guest holds anything, pointers into and out of user memory and the code included. */
        for (size_t b = 0; b < FUZZ_CHEAT_SIZE; b += 4u) {
            uint32_t word = fuzz_rand32();
            if ((word & 3u) != 0u) word = FUZZ_CHEAT_BASE + (word % (FUZZ_CHEAT_SIZE + 0x40u));
            memcpy(guest->ram + b, &word, sizeof(word));
        }
        err[0] = '\0';
        NkCheatSet *set = nk_cheats_load((const char *)mutated, cur_size, &config, &host, err, sizeof(err));
        if (set) {
            NkCheatSummary sum;
            loaded++;
            nk_cheats_summary(set, &sum);
            with_on += sum.on != 0u;
            with_refused += sum.refused != 0u;
            fuzz_cheat_set_runs(set, guest, &host);
            nk_cheats_free(set);
        } else {
            assert(err[0] != '\0');
        }
        /* Every 16th input also crosses the file boundary. */
        if ((i % 16u) == 0u) {
            write_file_bytes(cheat_path, mutated, cur_size);
            set = nk_cheats_load_file(cheat_path, &config, &host, err, sizeof(err));
            if (set) {
                from_file++;
                fuzz_cheat_set_runs(set, guest, &host);
                nk_cheats_free(set);
            }
        }
    }
    /* A file that is not there, and arguments that name nothing, are errors with a reason. */
    remove(cheat_path);
    err[0] = '\0';
    assert(nk_cheats_load_file(cheat_path, &config, &host, err, sizeof(err)) == NULL && err[0] != '\0');
    assert(nk_cheats_load(NULL, 4u, &config, &host, err, sizeof(err)) == NULL);
    assert(nk_cheats_load("", 0u, NULL, &host, err, sizeof(err)) == NULL);

    free(mutated);
    free(guest);
    printf("[FUZZ] Cheat files completed: %u/%u loaded (%u with a cheat on, %u with one refused), %u via the "
           "file loader, 0 crashes\n", loaded, iters, with_on, with_refused, from_file);
    fflush(stdout);
    /* The harness must reach both the applier and the refusals, or it proves nothing of either. */
    if (iters >= 100u) assert(with_on > iters / 4u && with_refused > iters / 4u);
}

/* ---- PSP-EDAT data files (#5124) -------------------------------------------
 * A synthetic EDAT: the 0x90-byte "\0PSPEDAT" header, then a PGD (flag 2, version key in
 * MAC_70) whose data is cipher type 1. Every key below is made up here: the DNAS key, the
 * three amctrl constants and the three KIRK rows the DRM BB MAC and cipher use. The fixture is
 * sealed with the reader's own MAC and cipher (the cipher is a keystream, so its decrypt mode
 * also seals), and the reader must take the version key back out of MAC_70 to read it. */
enum { EDATA_CAP = 0x120 + 0x400, EDATA_PLAIN = 69 };

typedef struct {
    const uint8_t *bytes;
    uint32_t size;
} EdataStored;

/* The reader may never ask for a byte past the stored file. */
static int edata_read_at(void *source, uint32_t offset, uint8_t *dst, uint32_t len) {
    const EdataStored *f = (const EdataStored *)source;
    assert((uint64_t)offset + len <= f->size);
    memcpy(dst, f->bytes + offset, len);
    return (int)len;
}

static NkKeystore *edata_keys(unsigned dnas_id) {
    static const int rows[3] = { 0x38, 0x39, 0x63 };
    static const char *const values[4] = { "amctrl.loc_1CD4", "amctrl.loc_1CE4",
                                            "amctrl.loc_1CF4", "amctrl.dnas_key1A90" };
    char json[1024];
    size_t at = (size_t)snprintf(json, sizeof(json),
                                 "{\"format\":\"" FUZZ_KEYSTORE_FORMAT "\",\"entries\":{");
    for (unsigned i = 0; i < 7u; i++) {
        uint8_t fake[16];
        char hex[33];
        fuzz_fake_key(fake, i == 6u ? dnas_id : 70u + i);
        fuzz_hex_encode(fake, sizeof(fake), hex);
        if (i < 3u)
            at += (size_t)snprintf(json + at, sizeof(json) - at, "%s\"kirk.keyvault.%d\":\"%s\"",
                                   i ? "," : "", rows[i], hex);
        else
            at += (size_t)snprintf(json + at, sizeof(json) - at, ",\"%s\":\"%s\"",
                                   values[i - 3u], hex);
        assert(at < sizeof(json));
    }
    at += (size_t)snprintf(json + at, sizeof(json) - at, "}}");
    assert(at < sizeof(json));
    NkKeystore *ks = nk_keystore_create();
    char err[256];
    assert(ks != NULL);
    assert(nk_keystore_load_json(ks, json, at, err, sizeof(err)) == NK_PSP_OK);
    return ks;
}

static void edata_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* MAC over the first end bytes of the PGD header, stored at end; type 3 wraps it again. */
static void edata_mac(NkPspCtx *ctx, uint8_t *h, int type, int end, const uint8_t *key) {
    MAC_KEY mac;
    assert(sceDrmBBMacInit(ctx, &mac, type) == 0);
    assert(sceDrmBBMacUpdate(ctx, &mac, h, end) == 0);
    assert(sceDrmBBMacFinal(ctx, &mac, h + end, key) == 0);
    if (type == 3) assert(kirk4(ctx, h + end, h + end, 16, 0x63) == KIRK_OPERATION_SUCCESS);
}

/* Seal an EDAT into file (EDATA_CAP bytes) with the descriptor fields given, the plaintext
 * 3i+7 and the version key vkey. Returns the stored size the fields describe. */
static uint32_t edata_make(NkPspCtx *ctx, uint8_t *file, int type, uint32_t data_size,
                           uint32_t block_size, uint32_t data_offset, const uint8_t vkey[16]) {
    const uint8_t *fixed = NULL;
    size_t len = 0;
    CIPHER_KEY cipher;
    uint8_t *h = file + 0x90;
    memset(file, 0, EDATA_CAP);
    memcpy(file, "\0PSPEDAT", 8);
    file[0x08] = 3;
    memcpy(file + 0x10, "EP0000-FUZZ00000_00-SYNTHETICEDAT000", 36);
    memcpy(h, "\0PGD", 4);
    h[4] = type == 1 ? 1 : 2;
    h[8] = 1;
    for (unsigned i = 0; i < 16; i++) {
        h[0x10 + i] = (uint8_t)(42 + i);
        h[0x30 + i] = (uint8_t)(90 - i);
    }
    edata_put32(h + 0x44, data_size);
    edata_put32(h + 0x48, block_size);
    edata_put32(h + 0x4c, data_offset);
    /* The plaintext is written only where all of it fits the buffer. */
    uint32_t padded = data_size <= EDATA_CAP ? (data_size + 15u) & ~15u : UINT32_MAX;
    if (data_offset >= 0x90u && data_offset <= EDATA_CAP - 0x90u &&
        padded <= EDATA_CAP - 0x90u - data_offset) {
        uint8_t *data = h + data_offset;
        for (uint32_t i = 0; i < data_size; i++) data[i] = (uint8_t)(3u * i + 7u);
        assert(sceDrmBBCipherInit(ctx, &cipher, 1, 2, h + 0x30, vkey, 0) == 0);
        if (padded) assert(sceDrmBBCipherUpdate(ctx, &cipher, data, (int)padded) == 0);
        assert(sceDrmBBCipherFinal(&cipher) == 0);
    }
    assert(sceDrmBBCipherInit(ctx, &cipher, 1, 2, h + 0x10, vkey, 0) == 0);
    assert(sceDrmBBCipherUpdate(ctx, &cipher, h + 0x30, 0x30) == 0);
    assert(sceDrmBBCipherFinal(&cipher) == 0);
    edata_mac(ctx, h, type, 0x70, vkey);
    assert(nk_psp_need(ctx, "amctrl.dnas_key1A90", &fixed, &len) == 0 && len == 16);
    edata_mac(ctx, h, type, 0x80, fixed);
    uint64_t end = 0x90u + (uint64_t)data_offset + ((uint64_t)data_size + 15u) / 16u * 16u;
    return end > UINT32_MAX ? UINT32_MAX : (uint32_t)end;
}

static SrPgd *edata_open(const uint8_t *file, uint32_t size, const NkKeystore *ks, SrPgdError *error) {
    *error = SR_PGD_ERROR_COUNT;
    SrPgd *p = sr_pgd_open_edata(file, size, ks, error);
    assert(p || *error < SR_PGD_ERROR_COUNT);
    return p;
}

/* Every block of an opened file reads back the plaintext, and nothing past it is served. */
static void edata_expect_plain(SrPgd *p, const uint8_t *file, uint32_t size) {
    EdataStored stored = { file, size };
    uint32_t bs = sr_pgd_block_size(p), total = sr_pgd_data_size(p), seen = 0;
    for (uint32_t index = 0; seen < total; index++) {
        const uint8_t *blk = sr_pgd_block(p, edata_read_at, &stored, index);
        uint32_t len = sr_pgd_block_len(p, index);
        assert(blk != NULL && len > 0u && len <= bs);
        for (uint32_t i = 0; i < len; i++) assert(blk[i] == (uint8_t)(3u * (seen + i) + 7u));
        seen += len;
    }
    assert(seen == total);
    assert(sr_pgd_block(p, edata_read_at, &stored, (total + bs - 1u) / bs) == NULL);
}

static void test_fuzz_edata(unsigned iters) {
    printf("[FUZZ] Testing PSP-EDAT data files (%u iterations)...\n", iters);
    fflush(stdout);
    static uint8_t file[EDATA_CAP];
    NkKeystore *ks = edata_keys(80u), *other = edata_keys(81u);
    NkPspCtx ctx;
    SrPgdError error;
    uint8_t vkey[16];
    for (unsigned i = 0; i < 16; i++) vkey[i] = (uint8_t)(5 * i + 1);
    nk_psp_ctx_init(&ctx, ks);

    /* The right keys: both fixed-key MAC types, the version key taken from MAC_70, blocks across
     * a boundary and a short last block. */
    for (int type = 1; type <= 3; type += 2) {
        uint32_t size = edata_make(&ctx, file, type, EDATA_PLAIN, 32u, 0x90u, vkey);
        SrPgd *p = edata_open(file, size, ks, &error);
        assert(p != NULL && sr_pgd_data_size(p) == EDATA_PLAIN && sr_pgd_block_size(p) == 32u);
        edata_expect_plain(p, file, size);
        sr_pgd_free(p);
    }
    assert(sr_pgd_is_edata(file, 8) && !sr_pgd_is_edata(file, 7) && !sr_pgd_is_edata(file + 1, 8));

    /* The wrong key: a file sealed under another DNAS key fails MAC_80, of both types. */
    for (int type = 1; type <= 3; type += 2) {
        uint32_t size = edata_make(&ctx, file, type, EDATA_PLAIN, 32u, 0x90u, vkey);
        assert(edata_open(file, size, other, &error) == NULL && error == SR_PGD_MAC_MISMATCH);
    }

    /* Damaged headers, each refused with its own cause. */
    uint32_t size = edata_make(&ctx, file, 1, EDATA_PLAIN, 32u, 0x90u, vkey);
    static const struct { uint32_t at; SrPgdError want; } flips[] = {
        {0x00, SR_PGD_HEADER_INVALID},       /* the EDAT magic */
        {0x07, SR_PGD_HEADER_INVALID},
        {0x90, SR_PGD_EDATA_NOT_DATA},       /* the PGD magic: a module, say */
        {0x93, SR_PGD_EDATA_NOT_DATA},
        {0x94, SR_PGD_MAC_MISMATCH},         /* the key index */
        {0x98, SR_PGD_CONTEXT_REQUIRED},     /* drm type 2 needs the console's own value */
        {0xa0, SR_PGD_MAC_MISMATCH},         /* the header key */
        {0xc4, SR_PGD_MAC_MISMATCH},         /* the encrypted descriptor */
        {0x100, SR_PGD_MAC_MISMATCH},        /* MAC_70, which MAC_80 covers */
        {0x110, SR_PGD_MAC_MISMATCH},        /* MAC_80 */
    };
    for (size_t i = 0; i < sizeof(flips) / sizeof(flips[0]); i++) {
        file[flips[i].at] ^= flips[i].at == 0x98 ? 3u : 1u;
        assert(edata_open(file, size, ks, &error) == NULL && error == flips[i].want);
        file[flips[i].at] ^= flips[i].at == 0x98 ? 3u : 1u;
    }
    SrPgd *whole = edata_open(file, size, ks, &error);
    assert(whole != NULL);
    sr_pgd_free(whole);
    assert(edata_open(file, SR_EDATA_PROBE_BYTES - 1u, ks, &error) == NULL &&
           error == SR_PGD_TRUNCATED);
    assert(edata_open(file, size - 1u, ks, &error) == NULL && error == SR_PGD_TRUNCATED);
    assert(sr_pgd_open_edata(NULL, size, ks, &error) == NULL && error == SR_PGD_HEADER_INVALID);

    /* Authentic descriptors with bad fields: the MACs pass, the fields do not. */
    static const struct { uint32_t data_size, block_size, data_offset; SrPgdError want; } bad[] = {
        {EDATA_PLAIN, 0u, 0x90u, SR_PGD_HEADER_INVALID},           /* no block size */
        {EDATA_PLAIN, 48u, 0x90u, SR_PGD_HEADER_INVALID},          /* not a power of two */
        {EDATA_PLAIN, 8u, 0x90u, SR_PGD_HEADER_INVALID},           /* below 16 */
        {EDATA_PLAIN, 0x200000u, 0x90u, SR_PGD_HEADER_INVALID},    /* past 1 MiB */
        {EDATA_PLAIN, 0x80000000u, 0x90u, SR_PGD_HEADER_INVALID},
        {EDATA_PLAIN, 32u, 0x80u, SR_PGD_HEADER_INVALID},          /* data inside the header */
        {EDATA_PLAIN, 32u, 0u, SR_PGD_HEADER_INVALID},
        {EDATA_PLAIN, 32u, 0xfffffff0u, SR_PGD_TRUNCATED},          /* offset that wraps 32 bits */
        {0xffffffffu, 32u, 0x90u, SR_PGD_TRUNCATED},                /* size that wraps when padded */
        {0xfffffff0u, 0x100000u, 0x90u, SR_PGD_TRUNCATED},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        (void)edata_make(&ctx, file, 3, bad[i].data_size, bad[i].block_size, bad[i].data_offset, vkey);
        assert(edata_open(file, EDATA_CAP, ks, &error) == NULL && error == bad[i].want);
        assert(edata_open(file, UINT32_MAX, ks, &error) == NULL);
    }
    /* An empty file of data opens and serves nothing. */
    size = edata_make(&ctx, file, 1, 0u, 16u, 0x90u, vkey);
    whole = edata_open(file, size, ks, &error);
    assert(whole != NULL && sr_pgd_data_size(whole) == 0u);
    edata_expect_plain(whole, file, size);
    sr_pgd_free(whole);

    /* Fuzz: authentic descriptors with random fields and random stored sizes, then random bytes
     * anywhere in the first 0x120. An open either names a cause or yields a view whose every
     * block lies inside the stored file (the reader asserts it) and reads back the plaintext. */
    unsigned opened = 0;
    for (unsigned it = 0; it < iters; it++) {
        uint32_t bs = 1u << (fuzz_rand32() % 22u);
        uint32_t ds = fuzz_rand32() % 4u ? fuzz_rand32() % 0x300u : fuzz_rand32();
        uint32_t off = fuzz_rand32() % 4u ? 0x80u + fuzz_rand32() % 0x60u : fuzz_rand32();
        uint32_t want = edata_make(&ctx, file, fuzz_rand32() % 2u ? 1 : 3, ds, bs, off, vkey);
        uint32_t stored = fuzz_rand32() % 3u ? want : fuzz_rand32() % (EDATA_CAP + 1u);
        if (stored > EDATA_CAP) stored = EDATA_CAP;
        if (fuzz_rand32() % 4u == 0u) {
            unsigned flips = 1u + fuzz_rand32() % 4u;
            for (unsigned f = 0; f < flips; f++)
                file[fuzz_rand32() % SR_EDATA_PROBE_BYTES] ^= (uint8_t)(1u + fuzz_rand32() % 255u);
        }
        SrPgd *p = edata_open(file, stored, ks, &error);
        if (!p) continue;
        opened++;
        uint64_t padded = ((uint64_t)sr_pgd_data_size(p) + 15u) & ~UINT64_C(15);
        assert(0x90u + (uint64_t)sr_pgd_data_offset(p) + padded <= stored);
        assert(sr_pgd_data_offset(p) >= 0x90u && sr_pgd_block_size(p) >= 16u &&
               sr_pgd_block_size(p) <= 0x100000u);
        /* Only header bytes were damaged, so an open that passed the MACs reads it all back. */
        edata_expect_plain(p, file, stored);
        sr_pgd_free(p);
    }
    printf("  -> PSP-EDAT: %u of %u fuzz cases opened inside their stored size.\n", opened, iters);
    nk_keystore_free(other);
    nk_keystore_free(ks);
}

int main(int argc, char **argv) {
    unsigned iters = 100;

    const char *env_iters = getenv("FUZZ_ITERS");
    iters = parse_fuzz_iterations("FUZZ_ITERS", env_iters, iters);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--iters") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "FUZZ_ITERS_INVALID: --iters needs a value\n");
                return 2;
            }
            iters = parse_fuzz_iterations("--iters", argv[++i], iters);
        } else {
            fprintf(stderr, "FUZZ_ARGUMENT_UNKNOWN: '%s' (the only option is --iters N)\n", argv[i]);
            return 2;
        }
    }

    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT));

    /* The slower stages run at most a fixed number of iterations. Each cap is stated up
     * front and in the final line, so a deep run never reads as deeper than it was. */
    enum { STAGE_COUNT = 14 };
    static const struct { const char *name; unsigned cap; } stages[STAGE_COUNT] = {
        {"iso", 1000u}, {"elf", 1000u}, {"package", 1000u}, {"library", 500u}, {"pgf", 4000u},
        {"archive", 4000u}, {"decrypt", 4000u}, {"keystore", 1000u}, {"inflate", 2000u},
        {"kirk", 2000u}, {"kle", 2000u}, {"npumdimg", 2000u}, {"ec", 2000u}, {"edata", 2000u}};
    unsigned run[STAGE_COUNT];
    char capped[512] = "";
    for (unsigned s = 0; s < STAGE_COUNT; s++) {
        run[s] = iters > stages[s].cap ? stages[s].cap : iters;
        if (run[s] < iters) {
            size_t used = strlen(capped);
            snprintf(capped + used, sizeof(capped) - used, "%s%s=%u", used ? ", " : "",
                     stages[s].name, run[s]);
        }
    }

    printf("=================================================================\n");
    printf("Starting Nakagawa deterministic parser fuzz suite (iters=%u)\n", iters);
    if (capped[0]) printf("Stages capped below iters: %s\n", capped);
    printf("=================================================================\n");
    fflush(stdout);

    test_fuzz_param_sfo(iters);
    test_fuzz_iso(run[0]);
    test_fuzz_elf_classifier(run[1]);
    test_fuzz_xb(iters);
    test_fuzz_prx(iters);
    test_fuzz_manifest(iters);
    test_fuzz_input_profile(iters);
    test_fuzz_cheats(iters);
    test_fuzz_cheats_reference(iters);
    test_fuzz_package(run[2]);
    test_fuzz_library(run[3]);
    test_fuzz_pgf_builder_bounds();
    test_fuzz_pgf(run[4]);
    test_fuzz_archive_vfs(run[5]);
    test_fuzz_decrypt_boundary(run[6]);
    test_fuzz_disc_member(run[6]);
    test_fuzz_keystore(run[7]);
    test_fuzz_inflate(run[8]);
    test_fuzz_kirk(run[9]);
    test_fuzz_kle(run[10]);
    test_fuzz_npumdimg(run[11]);
    test_fuzz_edata(run[13]);
    test_kirk_ecdsa_curve_names();
    test_ec_mod_n_is_bounded(run[12]);
    test_ec_verify();
    test_ec_unreduced_coordinates_are_refused();
    test_kle_decoding_ignores_host_alignment();
    test_kirk_pass_of_zero_bytes_is_refused();
    test_kirk_cmd1_key_comes_from_the_callers_ctx();
    test_kirk_commands_respect_outsize();
    test_kirk_cmd10_short_input_is_refused();

    printf("=================================================================\n");
    printf("ALL DETERMINISTIC PARSER FUZZ HARNESSES PASSED SUCCESSFULLY!\n");
    if (capped[0]) {
        printf("(iters=%u; stages capped below it: %s)\n", iters, capped);
    } else {
        printf("(iters=%u in every stage)\n", iters);
    }
    printf("=================================================================\n");
    return 0;
}
