/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef SR_PGD_API_H
#define SR_PGD_API_H

#include <stdint.h>
#include <stddef.h>

typedef enum {
    SR_PGD_HEADER_INVALID, SR_PGD_MAC_MISMATCH, SR_PGD_KEY_WRONG, SR_PGD_TRUNCATED,
    SR_PGD_CONTEXT_REQUIRED, SR_PGD_SETUP_UNAVAILABLE, SR_PGD_DISC_REQUIRED, SR_PGD_KEY_INVALID,
    SR_PGD_ERROR_COUNT
} SrPgdError;

typedef struct SrPgd SrPgd;

int sr_pgd_selftest(void);
int sr_pgd_keys_available(void);
const char *sr_pgd_keys_path(void);
SrPgd *sr_pgd_open(const uint8_t header[0x90], const uint8_t vkey[16],
                   uint32_t member_size, SrPgdError *error);
uint32_t sr_pgd_member_size(const SrPgd *p);
uint32_t sr_pgd_data_size(const SrPgd *p);
uint32_t sr_pgd_block_size(const SrPgd *p);
uint32_t sr_pgd_data_offset(const SrPgd *p);
const uint8_t *sr_pgd_block(SrPgd *p, uint32_t lba, uint32_t index);
uint32_t sr_pgd_block_len(const SrPgd *p, uint32_t index);
void sr_pgd_free(SrPgd *p);
#ifdef SR_HLE_THREAD_SELFTEST
SrPgd *sr_pgd_test_zero_view(void);
#endif

#endif
