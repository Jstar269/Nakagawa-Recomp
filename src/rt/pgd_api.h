/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef SR_PGD_API_H
#define SR_PGD_API_H

#include <stdint.h>
#include <stddef.h>

typedef enum {
    SR_PGD_HEADER_INVALID, SR_PGD_MAC_MISMATCH, SR_PGD_KEY_WRONG, SR_PGD_TRUNCATED,
    SR_PGD_CONTEXT_REQUIRED, SR_PGD_SETUP_UNAVAILABLE, SR_PGD_DISC_REQUIRED, SR_PGD_KEY_INVALID,
    /* PSP-EDAT (#5124): the file wraps no PGD data (an NPDRM module, say), and a protected file
     * from a source the reader does not decrypt (a file served in place of a disc member, an
     * archive, the font device, or a Memory Stick file opened for writing). */
    SR_PGD_EDATA_NOT_DATA, SR_PGD_EDATA_SOURCE,
    SR_PGD_ERROR_COUNT
} SrPgdError;

typedef struct SrPgd SrPgd;
struct NkKeystore;

/* Reads len bytes at a byte offset of the protected file as it is stored (its own ISO member or
 * Memory Stick file). Returns the count read, which may be short only at the end, or -1. */
typedef int (*SrPgdReadAt)(void *source, uint32_t offset, uint8_t *dst, uint32_t len);

/* A PSP-EDAT file: a 0x90-byte "\0PSPEDAT" header, then a PGD header and its data. */
#define SR_EDATA_HEADER_BYTES 0x90u
#define SR_EDATA_PROBE_BYTES (SR_EDATA_HEADER_BYTES + 0x90u)

int sr_pgd_selftest(void);
int sr_pgd_keys_available(void);
const char *sr_pgd_keys_path(void);
/* header is the 0x90 bytes at byte `start` of the stored file; its data offset counts from there. */
SrPgd *sr_pgd_open(const uint8_t header[0x90], const uint8_t vkey[16], uint32_t start,
                   uint32_t member_size, SrPgdError *error);
/* 1 when the first eight bytes are the PSP-EDAT magic "\0PSPEDAT". */
int sr_pgd_is_edata(const uint8_t *head, size_t len);
/* Open a PSP-EDAT file from its first SR_EDATA_PROBE_BYTES bytes and its stored size. keys is
 * NULL for the built-in tables and, for DRM type 2, the user's console file. */
SrPgd *sr_pgd_open_edata(const uint8_t head[SR_EDATA_PROBE_BYTES], uint32_t file_size,
                         const struct NkKeystore *keys, SrPgdError *error);
uint32_t sr_pgd_member_size(const SrPgd *p);
uint32_t sr_pgd_data_size(const SrPgd *p);
uint32_t sr_pgd_block_size(const SrPgd *p);
uint32_t sr_pgd_data_offset(const SrPgd *p);
/* Decrypt block index through read, which reads the stored file. NULL on a short or failed read. */
const uint8_t *sr_pgd_block(SrPgd *p, SrPgdReadAt read, void *source, uint32_t index);
uint32_t sr_pgd_block_len(const SrPgd *p, uint32_t index);
void sr_pgd_free(SrPgd *p);
#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only: an empty view, block size 0, which the caller owns and frees as any other view with
 * sr_pgd_free. NULL when there is no memory. */
SrPgd *sr_pgd_test_zero_view(void);
/* Test-only: open PSP-EDAT files with these keys instead of the built-in tables (NULL restores
 * them), so a selftest builds its fixtures with values it made up. */
void sr_pgd_test_use_keys(const struct NkKeystore *keys);
/* Test-only: while none is not 0, sr_pgd_keys_available reports that this build has no keys. */
void sr_pgd_test_no_keys(int none);
#endif

#endif
